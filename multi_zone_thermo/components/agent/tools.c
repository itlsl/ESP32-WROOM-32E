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
 *
 * 写操作（建/改/删/暂停任务）走的是 `task` 组件：模型给的是「以后做什么」，
 * 判定与执行都在设备端，不经过模型。
 */
#include "tools.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "cJSON.h"

#include "aliyun_mqtt.h"
#include "scheduler.h"
#include "sht4x.h"
#include "taskmgr.h"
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
   所以改这里之后一定要跑 tools_schemas_valid（llm 层每次请求前会验）。

   描述尽量短：7 张 schema 加起来约 2.5KB，而请求体上限是 12KB ——
   system 提示还要占 6KB，schema 写啰嗦了直接超。 */
const llm_tool_def_t g_agent_tools[] = {
    {
        .name = "read_status",
        .description = "读设备当前状态：6 路温度、环境温湿度、目标温度、模式、电源、定时表。",
        .parameters = "{\"type\":\"object\",\"properties\":{},\"required\":[]}",
    },
    {
        .name = "create_task",
        .description = "建一条以后要做的任务。定时：到点做一次或重复；"
                       "条件：某个读数持续满足才做。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"kind\":{\"type\":\"string\",\"enum\":[\"timer\",\"condition\"]},"
            "\"title\":{\"type\":\"string\"},"
            "\"act\":{\"type\":\"string\",\"enum\":[\"zone\",\"power\",\"target\",\"mode\",\"remind\"]},"
            "\"zone\":{\"type\":\"integer\",\"description\":\"1~6；0=全部（act=zone 时用）\"},"
            /* ⚠️ 折行的字面量拼起来后必须还是合法 JSON：
               续行开头少了 \" 的话，运行时串就变成 "description":zone:0…（值没引号），
               设备端 tools_schemas_valid() 判不过会**把 7 个工具整体丢掉**，
               模型就只剩「当前未提供任务创建工具」这句话可说了。 */
            "\"value\":{\"type\":\"integer\",\"description\":"
            "\"zone:0交回自动/1强制开/2强制关；power:0关/1开；target:℃；mode:0自动/3制热/5节能\"},"
            "\"delay_min\":{\"type\":\"integer\",\"description\":\"多少分钟以后做\"},"
            "\"repeat_min\":{\"type\":\"integer\",\"description\":\"每隔多少分钟重复一次\"},"
            "\"daily_hour\":{\"type\":\"integer\"},\"daily_min\":{\"type\":\"integer\"},"
            "\"once\":{\"type\":\"integer\",\"description\":\"1=只做这一次，0=每天\"},"
            "\"day_offset\":{\"type\":\"integer\",\"description\":\"0=下一个该时刻，1=明天\"},"
            "\"src\":{\"type\":\"integer\",\"description\":"
            "\"条件源：1~6=温室1~6温度，7=环境温度，8=环境湿度\"},"
            "\"thr\":{\"type\":\"number\",\"description\":\"阈值\"},"
            "\"above\":{\"type\":\"integer\",\"description\":\"1=高于阈值才做，0=低于\"},"
            "\"hold_min\":{\"type\":\"integer\",\"description\":\"要连续满足几分钟\"}"
            "},\"required\":[\"kind\",\"title\",\"act\"]}",
    },
    {
        .name = "create_flow",
        .description = "建一条流程任务：一串动作按顺序做，每步可以先等一会儿、带条件。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"title\":{\"type\":\"string\"},"
            "\"delay_min\":{\"type\":\"integer\"},"
            "\"daily_hour\":{\"type\":\"integer\"},\"daily_min\":{\"type\":\"integer\"},"
            "\"steps\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
            "\"act\":{\"type\":\"string\"},\"zone\":{\"type\":\"integer\"},"
            "\"value\":{\"type\":\"integer\"},\"wait_min\":{\"type\":\"integer\"},"
            "\"src\":{\"type\":\"integer\"},\"thr\":{\"type\":\"number\"},"
            "\"above\":{\"type\":\"integer\"}},\"required\":[\"act\"]}}"
            "},\"required\":[\"title\",\"steps\"]}",
    },
    {
        .name = "modify_task",
        .description = "改一条已有任务。只写要改的字段，没写的沿用原来的。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"seq\":{\"type\":\"integer\",\"description\":\"任务栏序号（1 起）\"},"
            "\"title\":{\"type\":\"string\"},"
            "\"delay_min\":{\"type\":\"integer\"},\"repeat_min\":{\"type\":\"integer\"},"
            "\"daily_hour\":{\"type\":\"integer\"},\"daily_min\":{\"type\":\"integer\"},"
            "\"once\":{\"type\":\"integer\"},\"day_offset\":{\"type\":\"integer\"},"
            "\"act\":{\"type\":\"string\"},\"zone\":{\"type\":\"integer\"},"
            "\"value\":{\"type\":\"integer\"},"
            "\"src\":{\"type\":\"integer\"},\"thr\":{\"type\":\"number\"},"
            "\"above\":{\"type\":\"integer\"},\"hold_min\":{\"type\":\"integer\"}"
            "},\"required\":[\"seq\"]}",
    },
    {
        .name = "delete_task",
        .description = "删掉一条任务。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"seq\":{\"type\":\"integer\",\"description\":\"任务栏序号（1 起）\"}"
            "},\"required\":[\"seq\"]}",
    },
    {
        .name = "set_task_paused",
        .description = "暂停或恢复一条任务。",
        .parameters =
            "{\"type\":\"object\",\"properties\":{"
            "\"seq\":{\"type\":\"integer\"},"
            "\"paused\":{\"type\":\"integer\",\"description\":\"1=暂停，0=恢复\"}"
            "},\"required\":[\"seq\",\"paused\"]}",
    },
    {
        .name = "clear_tasks",
        .description = "清空整个任务栏。",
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
/* 参数解析（模型的原始输出，不可信）                                   */
/* ------------------------------------------------------------------ */

/** 取一个字符串参数；没有就返回 false。 */
static bool jstr(const cJSON *o, const char *k, char *out, size_t len)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    if (!cJSON_IsString(v) || v->valuestring == NULL) {
        return false;
    }
    snprintf(out, len, "%s", v->valuestring);
    return true;
}

/** 取一个整数参数；没有就返回 def。 */
static int32_t jint(const cJSON *o, const char *k, int32_t def)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? (int32_t)v->valuedouble : def;
}

/** 取一个浮点参数；没有就返回 def。 */
static float jnum(const cJSON *o, const char *k, float def)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? (float)v->valuedouble : def;
}

/**
 * @brief 解析一个动作。
 *
 * 认不出来就返回 false —— **不猜**。模型说「zone」但没给 value，
 * 猜成 0（交回自动）等于是替它做决定。
 */
static bool parse_action(const cJSON *o, task_action_t *a)
{
    char act[16];
    if (!jstr(o, "act", act, sizeof(act))) {
        return false;
    }
    memset(a, 0, sizeof(*a));
    if (strcmp(act, "zone") == 0) {
        a->act = TASK_ACT_ZONE;
        a->zone = jint(o, "zone", -1);
        a->value = jint(o, "value", -1);
    } else if (strcmp(act, "power") == 0) {
        a->act = TASK_ACT_POWER;
        a->value = jint(o, "value", -1);
    } else if (strcmp(act, "target") == 0) {
        a->act = TASK_ACT_TARGET;
        a->value = jint(o, "value", -1);
    } else if (strcmp(act, "mode") == 0) {
        a->act = TASK_ACT_MODE;
        a->value = jint(o, "value", -1);
    } else if (strcmp(act, "remind") == 0) {
        a->act = TASK_ACT_REMIND;
    } else {
        return false;
    }
    return true;
}

/** 解析一个条件（src/thr/above/hold_min）。 */
static void parse_cond(const cJSON *o, task_cond_t *c)
{
    memset(c, 0, sizeof(*c));
    c->src = (uint8_t)jint(o, "src", 0);
    if (c->src == 0) {
        return; /* 无条件 */
    }
    c->thr = jnum(o, "thr", 0.0f);
    c->above = (uint8_t)(jint(o, "above", 1) != 0);
    c->hold_sec = jint(o, "hold_min", 0) * 60;
}

/* ------------------------------------------------------------------ */
/* 执行                                                                */
/* ------------------------------------------------------------------ */

/** 本轮对话建的第一个任务分配的组号 —— 一轮对话 = 一个需求组。 */
static uint32_t s_turn_group;

void agent_tools_begin_turn(void)
{
    s_turn_group = 0;
}

/** 建任务（flow = true 时是流程任务）。 */
static esp_err_t run_create(const cJSON *args, char *result, size_t len, bool flow)
{
    static task_req_t req;
    memset(&req, 0, sizeof(req));

    if (!jstr(args, "title", req.title, sizeof(req.title)) || req.title[0] == '\0') {
        snprintf(result, len, "任务得有个标题。");
        return ESP_ERR_INVALID_ARG;
    }

    if (flow) {
        req.type = TASK_TYPE_FLOW;
        const cJSON *steps = cJSON_GetObjectItem(args, "steps");
        if (!cJSON_IsArray(steps)) {
            snprintf(result, len, "流程任务要给出 steps 数组。");
            return ESP_ERR_INVALID_ARG;
        }
        const cJSON *s = NULL;
        cJSON_ArrayForEach(s, steps) {
            if (req.step_count >= TASK_STEP_MAX) {
                snprintf(result, len, "流程最多 %d 步。", TASK_STEP_MAX);
                return ESP_ERR_INVALID_ARG;
            }
            if (!parse_action(s, &req.steps[req.step_count].act)) {
                snprintf(result, len, "第 %d 步的动作认不出来"
                                      "（act 要填 zone/power/target/mode/remind）。",
                         req.step_count + 1);
                return ESP_ERR_INVALID_ARG;
            }
            req.steps[req.step_count].wait_sec = jint(s, "wait_min", 0) * 60;
            parse_cond(s, &req.steps[req.step_count].cond);
            req.step_count++;
        }
    } else {
        char kind[16];
        if (!jstr(args, "kind", kind, sizeof(kind))) {
            snprintf(result, len, "kind 要填 timer 或 condition。");
            return ESP_ERR_INVALID_ARG;
        }
        if (strcmp(kind, "timer") == 0) {
            req.type = TASK_TYPE_TIMER;
        } else if (strcmp(kind, "condition") == 0) {
            req.type = TASK_TYPE_COND;
        } else {
            snprintf(result, len, "kind 只能是 timer 或 condition。");
            return ESP_ERR_INVALID_ARG;
        }
        if (!parse_action(args, &req.act)) {
            snprintf(result, len, "动作认不出来（act 要填 zone/power/target/mode/remind）。");
            return ESP_ERR_INVALID_ARG;
        }
        parse_cond(args, &req.cond);
    }

    req.delay_minutes = jint(args, "delay_min", 0);
    req.repeat_minutes = jint(args, "repeat_min", 0);
    req.daily_hour = jint(args, "daily_hour", -1);
    req.daily_min = jint(args, "daily_min", -1);
    req.once = (uint8_t)jint(args, "once", 0);
    req.day_offset = jint(args, "day_offset", 0);

    /* 一轮对话里的所有任务共用一个组号 —— 任务栏按组显示成一条需求 */
    if (s_turn_group == 0) {
        s_turn_group = task_group_alloc();
    }
    req.group_id = s_turn_group;

    char reason[96];
    esp_err_t err = task_check(&req, reason, sizeof(reason));
    if (err != ESP_OK) {
        snprintf(result, len, "建不了：%s", reason);
        return err;
    }

    uint32_t id = 0;
    err = task_add(&req, &id);
    if (err == ESP_ERR_NO_MEM) {
        snprintf(result, len, "任务栏满了（最多 %d 条需求），先删掉一条再试。", TASK_GROUP_MAX);
        return err;
    }
    if (err != ESP_OK) {
        snprintf(result, len, "建不了：任务表满了，或者设备时间还没校准。");
        return err;
    }

    snprintf(result, len, "已建好任务（任务栏第 %d 条）：%s",
             task_group_seq_of(req.group_id), req.title);
    return ESP_OK;
}

/** 改任务：只改模型给了的字段。 */
static esp_err_t run_modify(const cJSON *args, char *result, size_t len)
{
    int seq = jint(args, "seq", 0);
    uint32_t gid = 0;
    if (seq < 1 || task_group_id_at(seq, &gid) != ESP_OK) {
        snprintf(result, len, "任务栏里没有第 %d 条。", seq);
        return ESP_ERR_NOT_FOUND;
    }

    static task_modify_t mod;
    memset(&mod, 0, sizeof(mod));

    /* 每个字段独立判断「模型给没给」—— 给了才改，没给的沿用旧的 */
    const cJSON *v;
    if ((v = cJSON_GetObjectItem(args, "title")) != NULL && cJSON_IsString(v)) {
        mod.has_title = 1;
        snprintf(mod.title, sizeof(mod.title), "%s", v->valuestring);
    }
    if ((v = cJSON_GetObjectItem(args, "delay_min")) != NULL && cJSON_IsNumber(v)) {
        mod.has_delay = 1;
        mod.delay_minutes = (int32_t)v->valuedouble;
    }
    if ((v = cJSON_GetObjectItem(args, "repeat_min")) != NULL && cJSON_IsNumber(v)) {
        mod.has_repeat = 1;
        mod.repeat_minutes = (int32_t)v->valuedouble;
    }
    if ((v = cJSON_GetObjectItem(args, "daily_hour")) != NULL && cJSON_IsNumber(v)) {
        mod.has_daily = 1;
        mod.daily_hour = (int32_t)v->valuedouble;
        mod.daily_min = jint(args, "daily_min", 0);
    }
    if ((v = cJSON_GetObjectItem(args, "once")) != NULL && cJSON_IsNumber(v)) {
        mod.has_once = 1;
        mod.once = (uint8_t)(v->valuedouble != 0);
    }
    if ((v = cJSON_GetObjectItem(args, "day_offset")) != NULL && cJSON_IsNumber(v)) {
        mod.has_days = 1;
        mod.day_offset = (int32_t)v->valuedouble;
    }
    if ((v = cJSON_GetObjectItem(args, "act")) != NULL) {
        if (!parse_action(args, &mod.act)) {
            snprintf(result, len, "动作认不出来。");
            return ESP_ERR_INVALID_ARG;
        }
        mod.has_act = 1;
    }
    if ((v = cJSON_GetObjectItem(args, "src")) != NULL && cJSON_IsNumber(v)) {
        parse_cond(args, &mod.cond);
        mod.has_cond = 1;
    }

    char reason[96];
    esp_err_t err = task_modify_group(gid, &mod, reason, sizeof(reason));
    if (err != ESP_OK) {
        snprintf(result, len, "改不了：%s", reason);
        return err;
    }
    snprintf(result, len, "第 %d 条已改好。", seq);
    return ESP_OK;
}

esp_err_t agent_tool_run(const llm_tool_t *call, char *result, size_t result_len)
{
    if (call == NULL || result == NULL || result_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    result[0] = '\0';

    /* 第一道：名字查白名单 */
    bool known = false;
    for (size_t i = 0; i < g_agent_tool_count; i++) {
        if (strcmp(call->name, g_agent_tools[i].name) == 0) {
            known = true;
            break;
        }
    }
    if (!known) {
        ESP_LOGW(TAG, "模型请求了不存在的工具：%s", call->name);
        snprintf(result, result_len, "没有这个工具。");
        return ESP_ERR_NOT_FOUND;
    }

    /* 第二道：速率限制 */
    if (!rate_allow()) {
        snprintf(result, result_len, "工具调用太频繁了，等一分钟再问。");
        return ESP_ERR_INVALID_STATE;
    }

    /* 参数超长被截断的一律拒绝：残缺的 JSON 猜不出模型想干什么 */
    if (call->overflow) {
        snprintf(result, result_len, "参数太长被截断了，这次调用作废。");
        return ESP_ERR_INVALID_SIZE;
    }

    /* 只读工具与无参工具不用解析参数 */
    if (strcmp(call->name, "read_status") == 0) {
        agent_status_snapshot(result, result_len);
        ESP_LOGI(TAG, "read_status 已执行（%u 字节）", (unsigned)strlen(result));
        return ESP_OK;
    }
    if (strcmp(call->name, "clear_tasks") == 0) {
        int groups = 0;
        int rules = 0;
        task_clear_all(&groups, &rules);
        snprintf(result, result_len, "任务栏已清空（删了 %d 条需求、%d 条规则）。", groups, rules);
        return ESP_OK;
    }

    cJSON *args = cJSON_Parse(call->args);
    if (args == NULL) {
        snprintf(result, result_len, "参数不是合法的 JSON。");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err;
    if (strcmp(call->name, "create_task") == 0) {
        err = run_create(args, result, result_len, false);
    } else if (strcmp(call->name, "create_flow") == 0) {
        err = run_create(args, result, result_len, true);
    } else if (strcmp(call->name, "modify_task") == 0) {
        err = run_modify(args, result, result_len);
    } else if (strcmp(call->name, "delete_task") == 0) {
        int seq = jint(args, "seq", 0);
        uint32_t gid = 0;
        if (seq < 1 || task_group_id_at(seq, &gid) != ESP_OK) {
            snprintf(result, result_len, "任务栏里没有第 %d 条。", seq);
            err = ESP_ERR_NOT_FOUND;
        } else {
            task_delete_group(gid);
            snprintf(result, result_len, "第 %d 条已删除。", seq);
            err = ESP_OK;
        }
    } else if (strcmp(call->name, "set_task_paused") == 0) {
        int seq = jint(args, "seq", 0);
        int paused = jint(args, "paused", 0);
        uint32_t gid = 0;
        if (seq < 1 || task_group_id_at(seq, &gid) != ESP_OK) {
            snprintf(result, result_len, "任务栏里没有第 %d 条。", seq);
            err = ESP_ERR_NOT_FOUND;
        } else {
            esp_err_t e = task_set_group_paused(gid, paused != 0);
            snprintf(result, result_len,
                     e == ESP_OK ? "第 %d 条已%s。" : "第 %d 条正在执行，等它跑完再%s。",
                     seq, paused ? "暂停" : "恢复");
            err = e;
        }
    } else {
        snprintf(result, result_len, "没有这个工具。");
        err = ESP_ERR_NOT_FOUND;
    }

    cJSON_Delete(args);
    ESP_LOGI(TAG, "工具 %s 执行：%s", call->name, esp_err_to_name(err));
    return err;
}
