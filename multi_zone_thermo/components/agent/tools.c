/**
 * @file tools.c
 * @brief 工具白名单与状态快照。
 *
 * 三道防线（缺一道模型就能干出预期外的事）：
 *   1. 名字查白名单 —— 不在表里连参数都不看；
 *   2. 参数查表转换 —— 不用 atoi 猜，认不出来就拒绝；
 *   3. 速率限制 —— 一分钟最多 10 次工具调用，防模型陷入「反复查」的循环。
 *
 * 阶段③只给一个只读工具，模型改不了任何设置。
 */
#include "tools.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "aliyun_mqtt.h"
#include "scheduler.h"
#include "sht4x.h"
#include "wifi_prov.h"
#include "zone_ctrl.h"

static const char *TAG = "agent_tools";

/* ------------------------------------------------------------------ */
/* 状态快照                                                            */
/* ------------------------------------------------------------------ */

static const char *mode_name(int mode)
{
    switch (mode) {
    case ZONE_MODE_AUTO: return "自动";
    case ZONE_MODE_COLD: return "制冷";
    case ZONE_MODE_HEAT: return "制热";
    case ZONE_MODE_FAN:  return "通风";
    case ZONE_MODE_ECO:  return "节能";
    default:             return "未知";
    }
}

/**
 * 往缓冲里追加一段，满了就停。
 *
 * 不用 snprintf 的返回值累加 —— 那个值是「本应写入的长度」，
 * 缓冲满了它照样往上涨，接着算就会越界。
 */
static void append(char *buf, size_t size, size_t *used, const char *text)
{
    if (*used >= size) {
        return;
    }
    int n = snprintf(buf + *used, size - *used, "%s", text);
    if (n <= 0) {
        return;
    }
    *used += (size_t)n;
    if (*used >= size) {
        *used = size - 1;   /* 被截断了，后面的不再追加 */
    }
}

void agent_status_snapshot(char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return;
    }
    out[0] = '\0';
    size_t used = 0;
    char line[192];

    /* 时间：没校准时明说，别让模型以为设备知道现在几点 */
    if (scheduler_time_valid()) {
        int y, mo, d, h, mi, s;
        scheduler_get_time(&y, &mo, &d, &h, &mi, &s);
        snprintf(line, sizeof(line), "时间 %04d-%02d-%02d %02d:%02d:%02d（北京时间）\n",
                 y, mo, d, h, mi, s);
    } else {
        snprintf(line, sizeof(line), "时间 尚未校时（设备还没联网对过时）\n");
    }
    append(out, out_len, &used, line);

    snprintf(line, sizeof(line),
             "电源 %s | 模式 %s | 目标 %.0f℃（上限 %.0f℃）\n"
             "回差 自动 %.1f℃ / 制热 %.1f℃ / 节能 %.1f℃\n",
             zone_ctrl_get_power() ? "开" : "关",
             mode_name(zone_ctrl_get_mode()),
             zone_ctrl_get_target(),
             zone_ctrl_get_max_target(),
             zone_ctrl_get_hysteresis(ZONE_MODE_AUTO),
             zone_ctrl_get_hysteresis(ZONE_MODE_HEAT),
             zone_ctrl_get_hysteresis(ZONE_MODE_ECO));
    append(out, out_len, &used, line);

    /* 环境温湿度：读数无效时明说，别显示 0 让人以为测到了 */
    float env_t = 0.0f;
    float env_rh = 0.0f;
    if (sht4x_get_latest(&env_t, &env_rh)) {
        snprintf(line, sizeof(line), "环境 %.1f℃ / %.0f%%RH\n", env_t, env_rh);
    } else {
        snprintf(line, sizeof(line), "环境 温湿度传感器不可用\n");
    }
    append(out, out_len, &used, line);

    /* 六路温室：编号、读数、是否在加热、是否被手动接管 */
    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        const zone_ctrl_state_t *z = zone_ctrl_get(i);
        if (z == NULL) {
            continue;
        }
        if (!zone_ctrl_is_enabled(i)) {
            snprintf(line, sizeof(line), "温室%d 未启用\n", i + 1);
        } else if (z->current < ZONE_TEMP_INVALID) {
            snprintf(line, sizeof(line), "温室%d 传感器异常\n", i + 1);
        } else {
            zone_manual_t m = zone_ctrl_get_manual(i);
            const char *takeover = (m == ZONE_MANUAL_ON)  ? "，已被手动强制开" :
                                   (m == ZONE_MANUAL_OFF) ? "，已被手动强制关" : "";
            snprintf(line, sizeof(line), "温室%d %.1f℃ %s%s\n",
                     i + 1, z->current, z->heating ? "加热中" : "未加热", takeover);
        }
        append(out, out_len, &used, line);
    }

    snprintf(line, sizeof(line), "WiFi %s | 云端 %s\n",
             wifi_prov_is_connected() ? "已连接" : "未连接",
             aliyun_mqtt_is_connected() ? "已连接" : "未连接");
    append(out, out_len, &used, line);

    /* 定时表：模型要能回答「有哪些定时」，不用再去查 */
    sched_task_t tasks[SCHED_MAX_TASKS];
    int n = scheduler_get_tasks(tasks, SCHED_MAX_TASKS);
    if (n <= 0) {
        append(out, out_len, &used, "定时表 空\n");
    } else {
        for (int i = 0; i < n; i++) {
            snprintf(line, sizeof(line), "定时%d %s %02d:%02d:%02d %s\n",
                     i + 1,
                     tasks[i].on ? "开机" : "关机",
                     tasks[i].hour, tasks[i].minute, tasks[i].second,
                     tasks[i].enabled ? "启用" : "停用");
            append(out, out_len, &used, line);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 工具表                                                              */
/* ------------------------------------------------------------------ */

/* schema 是手写 JSON：多一个括号整个请求就废，服务端只回「Syntax error at index N」。
   所以改这里之后一定要跑 tools_schemas_valid（llm 层每次请求前会验）。 */
const llm_tool_def_t g_agent_tools[] = {
    {
        .name = "read_status",
        .description = "读取设备当前状态：6 个温室的温度与加热情况、环境温湿度、"
                       "目标温度、模式、电源、定时表。",
        .parameters = "{\"type\":\"object\",\"properties\":{},\"required\":[]}",
    },
};

const size_t g_agent_tool_count = sizeof(g_agent_tools) / sizeof(g_agent_tools[0]);

/* ------------------------------------------------------------------ */
/* 速率限制                                                            */
/* ------------------------------------------------------------------ */

/** 一分钟最多几次工具调用。 */
#define TOOL_RATE_PER_MIN  10
#define TOOL_RATE_WINDOW_US (60LL * 1000000LL)

static int64_t s_rate_window_start_us;
static int s_rate_used;

/** 这次调用是否还在额度内（额度用完返回 false）。 */
static bool rate_allow(void)
{
    int64_t now = esp_timer_get_time();
    if (now - s_rate_window_start_us > TOOL_RATE_WINDOW_US) {
        s_rate_window_start_us = now;
        s_rate_used = 0;
    }
    if (s_rate_used >= TOOL_RATE_PER_MIN) {
        return false;
    }
    s_rate_used++;
    return true;
}

/* ------------------------------------------------------------------ */
/* 执行                                                                */
/* ------------------------------------------------------------------ */

esp_err_t agent_tool_run(const llm_tool_t *call, char *result, size_t result_len)
{
    if (call == NULL || result == NULL || result_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    result[0] = '\0';

    /* 第一道：名字查白名单 */
    if (strcmp(call->name, "read_status") != 0) {
        ESP_LOGW(TAG, "模型请求了不存在的工具：%s", call->name);
        snprintf(result, result_len, "没有这个工具。设备现在只能读状态，不能改任何设置。");
        return ESP_ERR_NOT_FOUND;
    }

    /* 第三道：速率限制（放在执行前，被限住的调用不算数） */
    if (!rate_allow()) {
        snprintf(result, result_len, "工具调用太频繁了，等一分钟再问。");
        return ESP_ERR_INVALID_STATE;
    }

    /* 参数超长被截断的一律拒绝：残缺的 JSON 猜不出模型想干什么 */
    if (call->overflow) {
        snprintf(result, result_len, "参数太长被截断了，这次调用作废。");
        return ESP_ERR_INVALID_SIZE;
    }

    agent_status_snapshot(result, result_len);
    ESP_LOGI(TAG, "read_status 已执行（%u 字节）", (unsigned)strlen(result));
    return ESP_OK;
}
