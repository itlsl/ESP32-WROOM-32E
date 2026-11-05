/*
 * aliyun_thing —— 物模型映射实现
 *
 * 只做翻译：zone_ctrl / scheduler  ⇄  ALINK JSON。
 * 本组件不持有任何温控状态，也不直接碰继电器。
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"

#include "aliyun_mqtt.h"
#include "aliyun_thing.h"
#include "scheduler.h"
#include "zone_ctrl.h"

#define TAG "aliyun_thing"

/** 上行报文体上限：26 个属性 + 8 条定时表 */
#define REPORT_BUF_SIZE 4096

/* 物模型属性标识符 */
#define PROP_TARGET_TEMP  "targetTemp"
#define PROP_POWER        "powerSwitch"
#define PROP_MODE         "mode"
#define PROP_MAX_TARGET   "maxTarget"
#define PROP_ENABLED_MASK "enabledMask"
#define PROP_TEMP_BASE    "temp"    /* temp1~temp6 */
#define PROP_HEATER_BASE  "heater"  /* heater1~heater6 */
#define PROP_MANUAL_BASE  "manual"  /* manual1~manual6 */
#define PROP_HYST_AUTO    "hystAuto"
#define PROP_HYST_HEAT    "hystHeat"
#define PROP_HYST_ECO     "hystEco"
#define PROP_SCHEDULE     "schedule"

/** 无效温度的上报哨兵值（℃）。
    传感器没插时上报这个值，web 与小程序据此显示 '--'。
    不能整条跳过 —— 跳过的话云端会保留上一次的读数，
    界面上会一直显示旧温度，而不是 '--'。 */
#define PROP_TEMP_INVALID (-99.0f)

/** 定时表结构体字段标识符 */
#define SCHED_FIELD_ENABLE "enable"
#define SCHED_FIELD_HOUR   "hour"
#define SCHED_FIELD_MINUTE "minute"
#define SCHED_FIELD_SECOND "second"
#define SCHED_FIELD_DAYS   "days"
#define SCHED_FIELD_ON     "on"

/* -------------------------------------------------------------------------
 * JSON 拼装
 * ---------------------------------------------------------------------- */

/** 简单的追加缓冲区，写满了就置 overflow 标记并停止追加 */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   overflow;
} json_buf_t;

/**
 * 往缓冲区追加一段格式化文本。
 */
static void jb_append(json_buf_t *b, const char *fmt, ...)
{
    if (b->overflow) {
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->buf + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);

    if (n < 0 || (size_t)n >= b->cap - b->len) {
        b->overflow = true;
        b->len = b->cap;
        return;
    }
    b->len += n;
}

/**
 * 打包全部物模型属性到 params 部分（不含外层花括号）。
 *
 * @param out 输出缓冲区
 * @param cap 缓冲区长度
 * @return 实际长度；写满时返回 -1
 */
static int build_params(char *out, size_t cap)
{
    json_buf_t b = { .buf = out, .cap = cap, .len = 0, .overflow = false };

    /* bool 属性必须上报 0/1，不能上报 JSON 的 true/false：
       阿里云物模型里 bool 的底层类型是 int32，上报 true/false 会被平台
       直接过滤掉，那个属性在云端快照里连 Value 都不会有。 */
    jb_append(&b, "\"%s\":%.1f", PROP_TARGET_TEMP, zone_ctrl_get_target());
    jb_append(&b, ",\"%s\":%d", PROP_POWER, zone_ctrl_get_power() ? 1 : 0);
    jb_append(&b, ",\"%s\":%d", PROP_MODE, zone_ctrl_get_mode());
    jb_append(&b, ",\"%s\":%.1f", PROP_MAX_TARGET, zone_ctrl_get_max_target());
    jb_append(&b, ",\"%s\":%u", PROP_ENABLED_MASK, zone_ctrl_get_enabled_mask());

    /* 各模式回差：起始加热阈值 = 目标温度 - 回差 */
    jb_append(&b, ",\"%s\":%.1f", PROP_HYST_AUTO, zone_ctrl_get_hysteresis(ZONE_MODE_AUTO));
    jb_append(&b, ",\"%s\":%.1f", PROP_HYST_HEAT, zone_ctrl_get_hysteresis(ZONE_MODE_HEAT));
    jb_append(&b, ",\"%s\":%.1f", PROP_HYST_ECO, zone_ctrl_get_hysteresis(ZONE_MODE_ECO));

    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        const zone_ctrl_state_t *z = zone_ctrl_get(i);

        /* 读数无效（传感器没插）时上报哨兵值 PROP_TEMP_INVALID，
           web 与小程序据此显示 '--'，同时这路也不参与加热判定。 */
        float temp = (z != NULL) ? z->current : PROP_TEMP_INVALID;
        if (temp <= ZONE_TEMP_INVALID) {
            temp = PROP_TEMP_INVALID;
        }
        jb_append(&b, ",\"%s%d\":%.1f", PROP_TEMP_BASE, i + 1, temp);
        jb_append(&b, ",\"%s%d\":%d", PROP_HEATER_BASE, i + 1,
                  (z != NULL && z->heating) ? 1 : 0);
        jb_append(&b, ",\"%s%d\":%d", PROP_MANUAL_BASE, i + 1,
                  (int)zone_ctrl_get_manual(i));
    }

    jb_append(&b, ",\"%s\":[", PROP_SCHEDULE);
    sched_task_t tasks[SCHED_MAX_TASKS];
    int n = scheduler_get_tasks(tasks, SCHED_MAX_TASKS);
    for (int i = 0; i < n; i++) {
        jb_append(&b,
                  "%s{\"%s\":%s,\"%s\":%u,\"%s\":%u,\"%s\":%u,\"%s\":%u,\"%s\":%s}",
                  i ? "," : "",
                  SCHED_FIELD_ENABLE, tasks[i].enabled ? "true" : "false",
                  SCHED_FIELD_HOUR,   tasks[i].hour,
                  SCHED_FIELD_MINUTE, tasks[i].minute,
                  SCHED_FIELD_SECOND, tasks[i].second,
                  SCHED_FIELD_DAYS,   tasks[i].days,
                  SCHED_FIELD_ON,     tasks[i].on ? "true" : "false");
    }
    jb_append(&b, "]");

    if (b.overflow) {
        return -1;
    }
    return (int)b.len;
}

/* -------------------------------------------------------------------------
 * 云端下行处理
 * ---------------------------------------------------------------------- */

/**
 * 读一个 JSON 里的布尔值。
 *
 * 阿里云物模型里 bool 的底层类型是 int32，平台下发时给的是 0/1 数字，
 * 不是 JSON 的 true/false。两种都要认，只认 true 会把 1 读成 false。
 *
 * @param item     JSON 节点
 * @param fallback 节点缺失或类型不对时的默认值
 * @return 布尔值
 */
static bool json_bool(const cJSON *item, bool fallback)
{
    if (item == NULL) {
        return fallback;
    }
    if (cJSON_IsBool(item)) {
        return cJSON_IsTrue(item);
    }
    if (cJSON_IsNumber(item)) {
        return item->valuedouble != 0;
    }
    return fallback;
}

/**
 * 解析云端下发的定时表数组。
 *
 * @param arr       数组节点
 * @param out       输出的任务数组
 * @param max       数组容量
 * @param out_count 实际条数
 * @return true 全部字段合法；false 有字段缺失或类型不对
 */
static bool parse_schedule(cJSON *arr, sched_task_t *out, int max, int *out_count)
{
    int n = 0;
    cJSON *item;

    cJSON_ArrayForEach(item, arr) {
        if (n >= max) {
            return false;
        }

        cJSON *enable = cJSON_GetObjectItemCaseSensitive(item, SCHED_FIELD_ENABLE);
        cJSON *hour   = cJSON_GetObjectItemCaseSensitive(item, SCHED_FIELD_HOUR);
        cJSON *minute = cJSON_GetObjectItemCaseSensitive(item, SCHED_FIELD_MINUTE);
        cJSON *second = cJSON_GetObjectItemCaseSensitive(item, SCHED_FIELD_SECOND);
        cJSON *days   = cJSON_GetObjectItemCaseSensitive(item, SCHED_FIELD_DAYS);
        cJSON *on     = cJSON_GetObjectItemCaseSensitive(item, SCHED_FIELD_ON);

        if (!cJSON_IsNumber(hour) || !cJSON_IsNumber(minute) ||
            !cJSON_IsNumber(second) || !cJSON_IsNumber(days)) {
            return false;
        }

        out[n].on      = json_bool(on, false);
        out[n].enabled = json_bool(enable, true);
        out[n].hour    = (uint8_t)hour->valuedouble;
        out[n].minute  = (uint8_t)minute->valuedouble;
        out[n].second  = (uint8_t)second->valuedouble;
        out[n].days    = (uint8_t)days->valuedouble;
        n++;
    }

    *out_count = n;
    return true;
}

/**
 * 把云端下发的属性写进设备。
 *
 * @param params  params 节点
 * @param changed 是否真的改了东西
 */
static void apply_params(cJSON *params, bool *changed)
{
    cJSON *item;

    item = cJSON_GetObjectItemCaseSensitive(params, PROP_TARGET_TEMP);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_target((float)item->valuedouble);
        *changed = true;
    }

    item = cJSON_GetObjectItemCaseSensitive(params, PROP_POWER);
    if (cJSON_IsBool(item)) {
        zone_ctrl_set_power(cJSON_IsTrue(item));
        *changed = true;
    } else if (cJSON_IsNumber(item)) {
        zone_ctrl_set_power(item->valuedouble != 0);
        *changed = true;
    }

    item = cJSON_GetObjectItemCaseSensitive(params, PROP_MODE);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_mode((int)item->valuedouble);
        *changed = true;
    }

    item = cJSON_GetObjectItemCaseSensitive(params, PROP_MAX_TARGET);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_max_target((float)item->valuedouble);
        *changed = true;
    }

    item = cJSON_GetObjectItemCaseSensitive(params, PROP_ENABLED_MASK);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_enabled_mask((uint32_t)item->valuedouble);
        *changed = true;
    }

    /* 各模式回差：值不合法时由 zone_ctrl 侧截到 0~10℃ */
    item = cJSON_GetObjectItemCaseSensitive(params, PROP_HYST_AUTO);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_hysteresis(ZONE_MODE_AUTO, (float)item->valuedouble);
        *changed = true;
    }

    item = cJSON_GetObjectItemCaseSensitive(params, PROP_HYST_HEAT);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_hysteresis(ZONE_MODE_HEAT, (float)item->valuedouble);
        *changed = true;
    }

    item = cJSON_GetObjectItemCaseSensitive(params, PROP_HYST_ECO);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_hysteresis(ZONE_MODE_ECO, (float)item->valuedouble);
        *changed = true;
    }

    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        char key[16];
        snprintf(key, sizeof(key), "%s%d", PROP_MANUAL_BASE, i + 1);

        item = cJSON_GetObjectItemCaseSensitive(params, key);
        if (cJSON_IsNumber(item)) {
            int m = (int)item->valuedouble;
            if (m < ZONE_MANUAL_AUTO || m > ZONE_MANUAL_OFF) {
                ESP_LOGW(TAG, "%s 的值 %d 非法，忽略", key, m);
                continue;
            }
            zone_ctrl_set_manual(i, (zone_manual_t)m);
            *changed = true;
        }
    }

    item = cJSON_GetObjectItemCaseSensitive(params, PROP_SCHEDULE);
    if (cJSON_IsArray(item)) {
        sched_task_t tasks[SCHED_MAX_TASKS];
        int count = 0;

        if (!parse_schedule(item, tasks, SCHED_MAX_TASKS, &count)) {
            ESP_LOGE(TAG, "定时表格式非法，整批拒绝");
            return;
        }

        esp_err_t err = scheduler_replace_all(tasks, count);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "定时表写入失败: %s", esp_err_to_name(err));
            return;
        }
        *changed = true;
    }
}

/**
 * 云端下行报文回调。
 *
 * 处理属性设置报文。阿里云在不同接口/版本下用的 method 名字不一样：
 * OpenAPI 的 SetDeviceProperty 下发的是 thing.service.property.set，
 * 而物模型里的属性设置用的是 thing.property.set，两种都要认。
 *
 * 其它 method 一律忽略，包括设备自己上报的回声
 * （自己发的报文没有 method 字段）。
 */
static void on_cloud_command(const char *payload, int len, void *ctx)
{
    cJSON *root = cJSON_ParseWithLength(payload, len);
    if (root == NULL) {
        ESP_LOGE(TAG, "云端报文不是合法 JSON");
        return;
    }

    cJSON *method = cJSON_GetObjectItemCaseSensitive(root, "method");
    bool is_set = cJSON_IsString(method) &&
                  (strcmp(method->valuestring, "thing.property.set") == 0 ||
                   strcmp(method->valuestring, "thing.service.property.set") == 0);
    if (!is_set) {
        ESP_LOGD(TAG, "忽略非属性设置报文");
        cJSON_Delete(root);
        return;
    }

    cJSON *params = cJSON_GetObjectItemCaseSensitive(root, "params");
    if (!cJSON_IsObject(params)) {
        cJSON_Delete(root);
        return;
    }

    bool changed = false;
    apply_params(params, &changed);

    if (!changed) {
        cJSON_Delete(root);
        return;
    }

    /* 记一条 INFO：云端改的是用户设置，改完就落盘（NVS）。
       这一句不是日志好看 —— 设备上的目标温度/模式/定时**只**可能被
       「云端下发属性」或「网页改」这两条路改掉，日志里没有痕迹的话，
       出了「设置被莫名重置」就完全查不出是谁干的。 */
    ESP_LOGI(TAG, "云端下发了属性设置，已应用到设备");

    /* 回读一次并用同一个 id 上报，云端才知道这次设置真的生效了。
       report 在 MQTT 事件任务里调用（该任务串行处理事件），用 static 安全，
       且和 aliyun_thing_report 的 static report 是不同变量，互不干扰。 */
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    const char *msg_id = cJSON_IsString(id) ? id->valuestring : NULL;

    static char report[REPORT_BUF_SIZE];
    int n = build_params(report, sizeof(report));
    if (n > 0) {
        aliyun_mqtt_reply_property(msg_id, report, n);
    }

    cJSON_Delete(root);
}

/* -------------------------------------------------------------------------
 * 对外接口
 * ---------------------------------------------------------------------- */

esp_err_t aliyun_thing_init(void)
{
    aliyun_mqtt_set_command_handler(on_cloud_command, NULL);
    ESP_LOGI(TAG, "物模型映射已就绪");
    return ESP_OK;
}

esp_err_t aliyun_thing_report(void)
{
    if (!aliyun_mqtt_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 报文体接近 1KB，放栈上会撑爆 main_task 的 3.5KB 栈。
       report 只在主循环里调用（单线程），用 static 安全。 */
    static char report[REPORT_BUF_SIZE];
    int n = build_params(report, sizeof(report));
    if (n < 0) {
        ESP_LOGE(TAG, "属性打包超长，上报失败");
        return ESP_ERR_INVALID_SIZE;
    }

    return aliyun_mqtt_publish_property(report, n);
}
