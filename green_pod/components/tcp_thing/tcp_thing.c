/*
 * tcp_thing —— GreenPod 终端协议层
 *
 * 上行：hello / state / heartbeat / cmd_result
 * 下行：auth（认证结果）/ cmd（控制指令）
 *
 * 字段名与终端侧 agent_docs/protocol.md 一致。
 * 温控判定全部留在 zone_ctrl，本组件只做「字段搬运」——
 * 终端和设备不会各自算一套「现在该不该加热」。
 */

#include "tcp_thing.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"

#include "cJSON.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "scheduler.h"
#include "tcp_client.h"
#include "zone_ctrl.h"

#define TAG "tcp_thing"

/** 协议版本，与终端侧 GP_PROTO_VERSION 一致 */
#define GP_PROTO_VERSION 1

/** 上行帧缓冲区 */
#define FRAME_BUF_SIZE 2048

/** 设备 ID 缓冲区 */
#define DEVICE_ID_LEN 32

/** 消息类型（JSON 的 "t" 字段） */
#define MSG_HELLO      "hello"
#define MSG_AUTH       "auth"
#define MSG_STATE      "state"
#define MSG_HEARTBEAT  "heartbeat"
#define MSG_CMD        "cmd"
#define MSG_CMD_RESULT "cmd_result"

/** 指令码（JSON 的 "c" 字段） */
#define CMD_SET_TARGET       "set_target"
#define CMD_SET_MAX_TARGET   "set_max_target"
#define CMD_SET_MODE         "set_mode"
#define CMD_SET_POWER        "set_power"
#define CMD_SET_ENABLED_MASK "set_enabled_mask"
#define CMD_SET_HYSTERESIS   "set_hysteresis"
#define CMD_SET_MANUAL       "set_manual"
#define CMD_SET_SCHEDULE     "set_schedule"

/** 参数与状态字段名 */
#define F_TARGET_TEMP   "targetTemp"
#define F_MAX_TARGET    "maxTarget"
#define F_MODE          "mode"
#define F_POWER         "powerSwitch"
#define F_ENABLED_MASK  "enabledMask"
#define F_HYST_AUTO     "hystAuto"
#define F_HYST_HEAT     "hystHeat"
#define F_HYST_ECO      "hystEco"
#define F_TEMP_BASE     "temp"    /* temp1~temp6 */
#define F_HEATING_BASE  "heating" /* heating1~heating6 */
#define F_MANUAL_BASE   "manual"  /* manual1~manual6 */
#define F_SCHEDULE      "schedule"

/** 定时表条目字段名 */
#define S_ENABLE "enable"
#define S_HOUR   "hour"
#define S_MINUTE "minute"
#define S_SECOND "second"
#define S_DAYS   "days"
#define S_ON     "on"

/** 指令码 → 数字的兼容映射。
    终端侧现存的 command_router 把 "c" 写成枚举数字，这里两种都认。 */
static const struct {
    int         code;
    const char *name;
} s_cmd_names[] = {
    { 1, CMD_SET_TARGET },
    { 2, CMD_SET_MAX_TARGET },
    { 3, CMD_SET_MODE },
    { 4, CMD_SET_POWER },
    { 5, CMD_SET_ENABLED_MASK },
    { 6, CMD_SET_HYSTERESIS },
    { 7, CMD_SET_MANUAL },
    { 8, CMD_SET_SCHEDULE },
};

/** 上行帧的请求标识，自增 */
static uint32_t s_msg_seq;

/** 设备 ID：前缀 + MAC 后 3 字节 */
static char s_device_id[DEVICE_ID_LEN];

/** 心跳计数：每 2 次状态上报带一次心跳 */
static int s_beat_count;

/* ------------------------------------------------------------------ */
/* JSON 构建辅助                                                        */
/* ------------------------------------------------------------------ */

/** 拼 JSON 用的缓冲区 */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   overflow;
} json_buf_t;

/**
 * 往 JSON 缓冲里追加一段格式化内容。
 *
 * 写不下时标记 overflow 并把 len 顶到末尾 —— snprintf 返回的是「本应写入的
 * 长度」，直接加到 len 上会让后面的下标越界。
 */
static void jb_append(json_buf_t *b, const char *fmt, ...)
{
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
 * 取下一个请求标识。
 * @return 静态缓冲区的字符串，下一次调用会被覆盖
 */
static const char *next_id(void)
{
    static char id[16];
    snprintf(id, sizeof(id), "%u", (unsigned int)(++s_msg_seq));
    return id;
}

/* ------------------------------------------------------------------ */
/* JSON 读取辅助                                                        */
/* ------------------------------------------------------------------ */

/**
 * 读一个 JSON 里的布尔值。
 *
 * 有的下发方给 JSON 的 true/false，有的给 0/1，两种都要认。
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
 * 取对象里的字符串字段。
 * @return 字段内容；不存在或类型不对时返回空串
 */
static const char *json_str(const cJSON *obj, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

/**
 * 把指令码节点转成命令名，兼容字符串与数字两种写法。
 * @return 命令名；无法识别时返回 NULL
 */
static const char *command_name(const cJSON *c)
{
    if (c == NULL) {
        return NULL;
    }
    if (cJSON_IsString(c)) {
        return c->valuestring;
    }
    if (cJSON_IsNumber(c)) {
        int code = (int)c->valuedouble;
        for (size_t i = 0; i < sizeof(s_cmd_names) / sizeof(s_cmd_names[0]); i++) {
            if (s_cmd_names[i].code == code) {
                return s_cmd_names[i].name;
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 上行                                                                */
/* ------------------------------------------------------------------ */

/**
 * 生成设备 ID：前缀 + MAC 地址后 3 字节的十六进制。
 *
 * 靠 MAC 区分板子，同一份固件烧到多块板上不会撞号。
 */
static void build_device_id(void)
{
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_device_id, sizeof(s_device_id), "%s-%02x%02x%02x",
             CONFIG_GP_DEVICE_ID_PREFIX, mac[3], mac[4], mac[5]);
}

/**
 * 发 hello 帧：上线握手，带设备 ID 与接入密钥。
 */
static void send_hello(void)
{
    char frame[256];
    snprintf(frame, sizeof(frame),
             "{\"t\":\"" MSG_HELLO "\",\"id\":\"%s\",\"proto\":%d,"
             "\"deviceId\":\"%s\",\"key\":\"%s\"}",
             next_id(), GP_PROTO_VERSION, s_device_id, CONFIG_GP_AUTH_KEY);
    tcp_client_send_line(frame);
    ESP_LOGI(TAG, "已发 hello，设备 ID %s", s_device_id);
}

/**
 * 打包全量状态。
 *
 * 字段名与协议一致。温度读数无效时上报哨兵值 ZONE_TEMP_INVALID，
 * 不能整条跳过 —— 跳过的话终端会保留上一次的读数，显示成旧温度。
 *
 * @param out 输出缓冲区
 * @param cap 缓冲区长度
 * @return true 打包成功；false 缓冲区不够
 */
static bool build_state(char *out, size_t cap)
{
    json_buf_t b = { .buf = out, .cap = cap, .len = 0, .overflow = false };

    jb_append(&b, "{\"t\":\"" MSG_STATE "\",\"id\":\"%s\",\"p\":{", next_id());
    jb_append(&b, "\"%s\":%.1f,\"%s\":%.1f,\"%s\":%d,\"%s\":%s,",
              F_TARGET_TEMP, zone_ctrl_get_target(),
              F_MAX_TARGET, zone_ctrl_get_max_target(),
              F_MODE, zone_ctrl_get_mode(),
              F_POWER, zone_ctrl_get_power() ? "true" : "false");
    jb_append(&b, "\"%s\":%u,", F_ENABLED_MASK, (unsigned int)zone_ctrl_get_enabled_mask());
    jb_append(&b, "\"%s\":%.1f,\"%s\":%.1f,\"%s\":%.1f,",
              F_HYST_AUTO, zone_ctrl_get_hysteresis(ZONE_MODE_AUTO),
              F_HYST_HEAT, zone_ctrl_get_hysteresis(ZONE_MODE_HEAT),
              F_HYST_ECO, zone_ctrl_get_hysteresis(ZONE_MODE_ECO));

    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        const zone_ctrl_state_t *z = zone_ctrl_get(i);

        float temp = (z != NULL) ? z->current : ZONE_TEMP_INVALID;
        if (temp <= ZONE_TEMP_INVALID) {
            temp = ZONE_TEMP_INVALID;
        }
        jb_append(&b, "\"%s%d\":%.1f,\"%s%d\":%s,\"%s%d\":%d,",
                  F_TEMP_BASE, i + 1, temp,
                  F_HEATING_BASE, i + 1, (z != NULL && z->heating) ? "true" : "false",
                  F_MANUAL_BASE, i + 1, (int)zone_ctrl_get_manual(i));
    }

    jb_append(&b, "\"%s\":[", F_SCHEDULE);
    sched_task_t tasks[SCHED_MAX_TASKS];
    int n = scheduler_get_tasks(tasks, SCHED_MAX_TASKS);
    for (int i = 0; i < n; i++) {
        jb_append(&b,
                  "%s{\"%s\":%s,\"%s\":%u,\"%s\":%u,\"%s\":%u,\"%s\":%u,\"%s\":%s}",
                  i ? "," : "",
                  S_ENABLE, tasks[i].enabled ? "true" : "false",
                  S_HOUR, tasks[i].hour,
                  S_MINUTE, tasks[i].minute,
                  S_SECOND, tasks[i].second,
                  S_DAYS, tasks[i].days,
                  S_ON, tasks[i].on ? "true" : "false");
    }
    jb_append(&b, "]}}");

    return !b.overflow;
}

/**
 * 回一条指令回执，id 原样带回，终端靠它匹配挂起的指令。
 */
static void send_result(const char *id, bool ok, const char *err)
{
    char frame[256];
    snprintf(frame, sizeof(frame),
             "{\"t\":\"" MSG_CMD_RESULT "\",\"id\":\"%s\",\"ok\":%s,\"err\":\"%s\"}",
             (id != NULL) ? id : "", ok ? "true" : "false", (err != NULL) ? err : "");
    tcp_client_send_line(frame);
}

/* ------------------------------------------------------------------ */
/* 下行                                                                */
/* ------------------------------------------------------------------ */

/**
 * 解析终端下发的定时表数组。
 *
 * 校验比「字段在不在」更多一层：**范围**也要查。
 * 不查范围的话，超界的值会被 `(uint8_t)` 悄悄截断 —— 例如 days=300 截成 44，
 * 44 恰好是个合法的星期掩码，于是被当成「设了 44」接受，用户完全不知道自己填错了。
 *
 * @param arr       数组节点
 * @param out       输出的任务数组
 * @param max       数组容量
 * @param out_count 实际条数
 * @param err       出错原因（中文，终端直接透传给用户）
 * @param err_cap   err 缓冲区长度
 * @return true 全部条目合法；false 有条目不合法
 */
static bool parse_schedule(const cJSON *arr, sched_task_t *out, int max, int *out_count,
                           char *err, size_t err_cap)
{
    int n = 0;
    const cJSON *item;

    cJSON_ArrayForEach(item, arr) {
        if (n >= max) {
            snprintf(err, err_cap, "定时表条目超限: %d（最多 %d 条）", n + 1, max);
            return false;
        }

        const cJSON *hour   = cJSON_GetObjectItemCaseSensitive(item, S_HOUR);
        const cJSON *minute = cJSON_GetObjectItemCaseSensitive(item, S_MINUTE);
        const cJSON *second = cJSON_GetObjectItemCaseSensitive(item, S_SECOND);
        const cJSON *days   = cJSON_GetObjectItemCaseSensitive(item, S_DAYS);

        if (!cJSON_IsNumber(hour) || !cJSON_IsNumber(minute) ||
            !cJSON_IsNumber(second) || !cJSON_IsNumber(days)) {
            snprintf(err, err_cap, "定时表第 %d 条缺少 hour/minute/second/days", n);
            return false;
        }

        /* 范围校验：查原值，不查截断后的值 */
        const struct { const cJSON *node; const char *name; double lo, hi; } fields[] = {
            { hour,   S_HOUR,   0, 23 },
            { minute, S_MINUTE, 0, 59 },
            { second, S_SECOND, 0, 59 },
            { days,   S_DAYS,   1, SCHED_DAILY },
        };
        for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
            double v = fields[i].node->valuedouble;
            if (v < fields[i].lo || v > fields[i].hi) {
                snprintf(err, err_cap, "定时表第 %d 条 %s 越界: %.0f",
                         n, fields[i].name, v);
                return false;
            }
        }

        out[n].on      = json_bool(cJSON_GetObjectItemCaseSensitive(item, S_ON), false);
        out[n].enabled = json_bool(cJSON_GetObjectItemCaseSensitive(item, S_ENABLE), true);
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
 * 把参数对象里认识的字段逐个落到设备上。
 *
 * 参数对象是「整包」语义：出现哪个字段就改哪个，没出现的保持原样。
 * 终端既可能单独下发一个参数，也可能把多个参数打包在一条指令里下发，
 * 这里按「谁出现谁生效」处理，两种都能吃下。
 *
 * @param args   参数对象
 * @param err   出错原因
 * @param cap   err 缓冲区长度
 * @return true 全部应用成功
 */
static bool apply_params(const cJSON *args, char *err, size_t cap)
{
    if (!cJSON_IsObject(args)) {
        snprintf(err, cap, "缺少参数");
        return false;
    }

    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, F_TARGET_TEMP);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_target((float)item->valuedouble);
    }

    item = cJSON_GetObjectItemCaseSensitive(args, F_MAX_TARGET);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_max_target((float)item->valuedouble);
    }

    item = cJSON_GetObjectItemCaseSensitive(args, F_MODE);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_mode((int)item->valuedouble);
    }

    item = cJSON_GetObjectItemCaseSensitive(args, F_POWER);
    if (cJSON_IsBool(item) || cJSON_IsNumber(item)) {
        zone_ctrl_set_power(json_bool(item, false));
    }

    item = cJSON_GetObjectItemCaseSensitive(args, F_ENABLED_MASK);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_enabled_mask((uint32_t)item->valuedouble);
    }

    /* 各模式回差：值不合法时由 zone_ctrl 侧截到 0~10℃ */
    item = cJSON_GetObjectItemCaseSensitive(args, F_HYST_AUTO);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_hysteresis(ZONE_MODE_AUTO, (float)item->valuedouble);
    }

    item = cJSON_GetObjectItemCaseSensitive(args, F_HYST_HEAT);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_hysteresis(ZONE_MODE_HEAT, (float)item->valuedouble);
    }

    item = cJSON_GetObjectItemCaseSensitive(args, F_HYST_ECO);
    if (cJSON_IsNumber(item)) {
        zone_ctrl_set_hysteresis(ZONE_MODE_ECO, (float)item->valuedouble);
    }

    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        char key[16];
        snprintf(key, sizeof(key), "%s%d", F_MANUAL_BASE, i + 1);

        item = cJSON_GetObjectItemCaseSensitive(args, key);
        if (cJSON_IsNumber(item)) {
            int m = (int)item->valuedouble;
            if (m < ZONE_MANUAL_AUTO || m > ZONE_MANUAL_OFF) {
                ESP_LOGW(TAG, "%s 的值 %d 非法，忽略", key, m);
                continue;
            }
            zone_ctrl_set_manual(i, (zone_manual_t)m);
        }
    }

    item = cJSON_GetObjectItemCaseSensitive(args, F_SCHEDULE);
    if (cJSON_IsArray(item)) {
        sched_task_t tasks[SCHED_MAX_TASKS];
        int count = 0;

        /* 定时表是整张表：有一条不合法就整批拒绝，
           宁可让终端显示「设置失败」重发，也不能一半生效一半不生效。 */
        if (!parse_schedule(item, tasks, SCHED_MAX_TASKS, &count, err, cap)) {
            return false;   /* err 里已经是具体原因（哪一条哪个字段越界） */
        }

        esp_err_t err_code = scheduler_replace_all(tasks, count);
        if (err_code != ESP_OK) {
            snprintf(err, cap, "定时表写入失败");
            return false;
        }
    }

    return true;
}

/**
 * 应用单路手动接管指令：参数为 {"zone":0,"manual":1}。
 */
static bool apply_manual(const cJSON *args, char *err, size_t cap)
{
    if (!cJSON_IsObject(args)) {
        snprintf(err, cap, "缺少参数");
        return false;
    }

    const cJSON *zone   = cJSON_GetObjectItemCaseSensitive(args, "zone");
    const cJSON *manual = cJSON_GetObjectItemCaseSensitive(args, "manual");
    if (!cJSON_IsNumber(zone) || !cJSON_IsNumber(manual)) {
        snprintf(err, cap, "缺少 zone 或 manual");
        return false;
    }

    int z = (int)zone->valuedouble;
    int m = (int)manual->valuedouble;
    if (z < 0 || z >= ZONE_CTRL_COUNT) {
        snprintf(err, cap, "路序号越界");
        return false;
    }
    if (m < ZONE_MANUAL_AUTO || m > ZONE_MANUAL_OFF) {
        snprintf(err, cap, "接管状态非法");
        return false;
    }

    zone_ctrl_set_manual(z, (zone_manual_t)m);
    return true;
}

/**
 * 应用回差指令：参数为 {"mode":0,"hyst":1.0}。
 */
static bool apply_hysteresis(const cJSON *args, char *err, size_t cap)
{
    if (!cJSON_IsObject(args)) {
        snprintf(err, cap, "缺少参数");
        return false;
    }

    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(args, F_MODE);
    const cJSON *hyst = cJSON_GetObjectItemCaseSensitive(args, "hyst");
    if (!cJSON_IsNumber(mode) || !cJSON_IsNumber(hyst)) {
        snprintf(err, cap, "缺少 mode 或 hyst");
        return false;
    }

    int m = (int)mode->valuedouble;
    if (m != ZONE_MODE_AUTO && m != ZONE_MODE_HEAT && m != ZONE_MODE_ECO) {
        snprintf(err, cap, "该模式没有回差");
        return false;
    }

    zone_ctrl_set_hysteresis(m, (float)hyst->valuedouble);
    return true;
}

/**
 * 处理一条下行指令帧。
 */
static void handle_cmd(const cJSON *frame)
{
    const char *id = json_str(frame, "id");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(frame, "a");
    const char *cmd = command_name(cJSON_GetObjectItemCaseSensitive(frame, "c"));

    if (cmd == NULL) {
        ESP_LOGW(TAG, "指令码无法识别");
        send_result(id, false, "指令码无法识别");
        return;
    }

    char err[64] = "";
    bool ok;

    if (strcmp(cmd, CMD_SET_MANUAL) == 0) {
        ok = apply_manual(args, err, sizeof(err));
    } else if (strcmp(cmd, CMD_SET_HYSTERESIS) == 0) {
        ok = apply_hysteresis(args, err, sizeof(err));
    } else {
        /* 其余指令都走「整包参数」这条路径：谁出现谁生效 */
        ok = apply_params(args, err, sizeof(err));
    }

    if (ok) {
        ESP_LOGI(TAG, "指令 %s 已执行", cmd);
    } else {
        ESP_LOGW(TAG, "指令 %s 失败：%s", cmd, err);
    }
    send_result(id, ok, err);
}

/**
 * 处理一帧下行消息。
 */
static void handle_line(const char *line)
{
    cJSON *frame = cJSON_Parse(line);
    if (frame == NULL) {
        ESP_LOGW(TAG, "收到非法 JSON 帧");
        return;
    }

    const char *t = json_str(frame, "t");

    if (strcmp(t, MSG_AUTH) == 0) {
        const char *result = json_str(frame, "result");
        if (strcmp(result, "ok") == 0) {
            ESP_LOGI(TAG, "终端认证通过");
        } else {
            ESP_LOGE(TAG, "终端认证被拒：%s", result);
            /* 认证没过就没资格继续占用这条连接，断开让客户端退避重连 */
            tcp_client_disconnect();
        }
    } else if (strcmp(t, MSG_CMD) == 0) {
        handle_cmd(frame);
    } else {
        ESP_LOGD(TAG, "忽略未知消息类型：%s", t);
    }

    cJSON_Delete(frame);
}

/**
 * 连接状态变化：连上就重新握手，断开就忘掉一切。
 */
static void on_connected(bool connected)
{
    if (connected) {
        send_hello();
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

esp_err_t tcp_thing_start(void)
{
    build_device_id();

    tcp_client_set_line_handler(handle_line);
    tcp_client_set_event_handler(on_connected);

    esp_err_t err = tcp_client_start();
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "协议层已启动，设备 ID %s", s_device_id);
    return ESP_OK;
}

void tcp_thing_report(void)
{
    if (!tcp_client_is_connected()) {
        return;
    }

    static char frame[FRAME_BUF_SIZE];
    if (!build_state(frame, sizeof(frame))) {
        ESP_LOGE(TAG, "状态帧超过 %d 字节，丢弃", FRAME_BUF_SIZE);
        return;
    }
    tcp_client_send_line(frame);

    /* 心跳与状态一起发：每 2 次状态上报带一次心跳帧 */
    if (++s_beat_count >= 2) {
        s_beat_count = 0;
        char hb[64];
        snprintf(hb, sizeof(hb),
                 "{\"t\":\"" MSG_HEARTBEAT "\",\"id\":\"%s\"}", next_id());
        tcp_client_send_line(hb);
    }
}

bool tcp_thing_is_connected(void)
{
    return tcp_client_is_connected();
}
