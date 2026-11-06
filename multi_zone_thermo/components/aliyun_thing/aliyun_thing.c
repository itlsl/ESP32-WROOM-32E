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
#include "nvs.h"
#include "nvs_flash.h"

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
#define PROP_AUTH_PWD     "authPwd"   /* 云端下发：设备管理口令的 SHA-256 */
#define PROP_AUTH_OK      "authOk"    /* 设备上报：本次开机是否已认证 */
#define PROP_AUTH_SEQ     "authSeq"   /* 设备上报：云端认证尝试序号 */

/** 云端门禁状态存 NVS：命名空间与键 */
#define NVS_NS_CLOUD      "mzt_cloud"
#define NVS_KEY_GATE      "gate"      /* u8：1 = 未认证的云端下发会被拒绝 */
#define NVS_KEY_SEQ       "seq"       /* u32：云端认证尝试序号 */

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
 * 云端认证
 *
 * 小程序走的是阿里云 OpenAPI，不经过设备的网页，网页那套登录对它无效 ——
 * 拿到 RAM AK 的人可以直接改目标温度，等于把加热器交出去。
 * 所以小程序要把设备管理口令的哈希发下来（authPwd 属性），
 * 设备拿它跟 NVS 里存的那个哈希比对：一样就放行本次开机的云端下发，
 * 不一样就整条拒绝，小程序提示密码错误、重新输入。
 *
 * 三条约定：
 *   - 口令哈希由 web_server 持有（它才是口令的存储方），本组件只负责比对
 *   - authPwd 绝不上报：一旦回显，AK 持有者一次读快照就把口令哈希拿走了
 *   - 门禁在「第一次认证成功」之后才启用并持久化：云端物模型还没发布
 *     authPwd 属性时，设备行为跟以前完全一样，不会把用户堵死
 * ---------------------------------------------------------------------- */

/** 口令哈希校验回调，由 web_server 注册 */
static aliyun_digest_check_t s_digest_check;

/** 本次开机是否已通过云端认证 */
static bool s_cloud_authed;

/** 门禁是否已启用（NVS 持久化，重启后仍然生效） */
static bool s_gate_enabled;

/** 云端认证尝试序号。
 *
 * 小程序判断「设备到底处理了没有」靠它：认证成功时 authOk 会留在云端，
 * 下次输错密码时，小程序在设备回复到达之前读快照，读到的是**上一次留下的
 * 旧值** —— 光看 authOk 会把「密码错误」当成「登录成功」。
 *
 * 序号每次认证尝试都加一，小程序等它变了，就说明「设备处理了我这次尝试」，
 * 这时的 authOk 才是这次的结果。
 *
 * 持久化（NVS）是为了让序号在重启后继续往上走 —— 小程序读到的基准值
 * 就不会出现「比设备当前的还大」这种倒退情况。
 */
static uint32_t s_auth_seq;

/** 最近一次认证尝试的随机串（小程序给的，设备原样带回） */
#define AUTH_TOKEN_MAX 40
static char s_auth_token[AUTH_TOKEN_MAX];

/** 最近一次认证尝试的结果，回给小程序时跟随机串拼在一起 */
#define AUTH_RESULT_OK   "ok"
#define AUTH_RESULT_FAIL "fail"
static const char *s_auth_result = AUTH_RESULT_FAIL;

/**
 * 从 NVS 读门禁状态。
 */
static void gate_load(void)
{
    nvs_handle_t h;

    if (nvs_open(NVS_NS_CLOUD, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v = 0;
    if (nvs_get_u8(h, NVS_KEY_GATE, &v) == ESP_OK) {
        s_gate_enabled = (v != 0);
    }
    uint32_t seq = 0;
    if (nvs_get_u32(h, NVS_KEY_SEQ, &seq) == ESP_OK) {
        s_auth_seq = seq;
    }
    nvs_close(h);

    if (s_gate_enabled) {
        ESP_LOGI(TAG, "云端门禁已启用：未认证的云端下发会被拒绝");
    }
}

/**
 * 把认证尝试序号写进 NVS（跨重启保持单调递增）。
 */
static void seq_save(void)
{
    nvs_handle_t h;

    if (nvs_open(NVS_NS_CLOUD, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS %s 失败", NVS_NS_CLOUD);
        return;
    }
    nvs_set_u32(h, NVS_KEY_SEQ, s_auth_seq);
    nvs_commit(h);
    nvs_close(h);
}

/**
 * 把门禁状态写进 NVS。
 *
 * @param on true = 启用门禁
 */
static void gate_save(bool on)
{
    nvs_handle_t h;

    if (nvs_open(NVS_NS_CLOUD, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS %s 失败", NVS_NS_CLOUD);
        return;
    }
    nvs_set_u8(h, NVS_KEY_GATE, on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

/**
 * 这条云端下发能不能执行。
 *
 * @return true 表示放行
 */
static bool cloud_write_allowed(void)
{
    if (s_cloud_authed) {
        return true;
    }
    /* 门禁还没启用（还没认证成功过）：一切照旧 */
    return !s_gate_enabled;
}

/**
 * 处理一条云端认证报文。
 *
 * @param digest 小程序下发的口令哈希（SHA-256 小写十六进制）
 */
static void handle_cloud_auth(const char *value)
{
    bool ok = false;

    /* 每来一次认证尝试，序号加一 —— 只是个诊断用的计数器 */
    s_auth_seq++;
    seq_save();

    /* 小程序发的是 "<随机串>:<口令哈希>"。
       随机串是它这次尝试的凭据，设备把结果**连着随机串**报回去，
       小程序只认领带自己随机串的那条 —— 否则它会读到上一次尝试
       留在云端的旧结果（阿里云的属性入库比 MQTT 投递慢一拍，
       这个 race 真实存在，光靠「结果变了没」判断不可靠）。 */
    char token[AUTH_TOKEN_MAX] = "";
    const char *hash = value;
    const char *colon = strchr(value, ':');

    if (colon != NULL) {
        size_t n = (size_t)(colon - value);
        if (n >= sizeof(token)) {
            n = sizeof(token) - 1;
        }
        memcpy(token, value, n);
        token[n] = '\0';
        hash = colon + 1;
    }

    if (s_digest_check == NULL) {
        /* 口令的持有方（web_server）没注册校验回调 —— 那样所有口令都会被判为不符。
           这属于接线漏了，日志要跟「密码打错」区分开，否则查起来抓瞎。 */
        ESP_LOGE(TAG, "云端认证失败：口令校验回调没有注册");
    } else {
        ok = s_digest_check(hash);

        if (ok) {
            s_cloud_authed = true;

            if (!s_gate_enabled) {
                s_gate_enabled = true;
                gate_save(true);
                ESP_LOGI(TAG, "云端门禁已启用：以后未认证的云端下发会被拒绝");
            }
            ESP_LOGI(TAG, "云端认证通过，本次开机的云端下发已放行");
        } else {
            /* 只记长度，不记内容 —— 内容就是口令的哈希，不能进日志 */
            ESP_LOGW(TAG, "云端认证失败：口令与设备设置的不一致（收到的哈希长度 %d）",
                     (int)strlen(hash));
        }
    }

    /* 记住这次尝试的随机串与结果 */
    strncpy(s_auth_token, token, sizeof(s_auth_token) - 1);
    s_auth_token[sizeof(s_auth_token) - 1] = '\0';
    s_auth_result = ok ? AUTH_RESULT_OK : AUTH_RESULT_FAIL;

    /* 立刻回读认证结果：小程序要靠它判断密码输对了没有，不能等 5 秒的上报周期。
       authPwd 回的是 "<随机串>:ok|fail" —— **哈希绝不回显**，
       但随机串要带上，小程序靠它认领「这次的结果」。 */
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "\"%s\":\"%s:%s\",\"%s\":%d",
                     PROP_AUTH_PWD, s_auth_token, s_auth_result,
                     PROP_AUTH_OK, ok ? 1 : 0);
    aliyun_mqtt_publish_property(buf, n);
}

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

    /* 认证状态。authPwd 绝不能出现在这里 —— 一旦回显，
       拿到 RAM AK 的人一次 QueryDevicePropertyStatus 就把口令哈希拿走了。 */
    jb_append(&b, ",\"%s\":%d", PROP_AUTH_OK, s_cloud_authed ? 1 : 0);
    jb_append(&b, ",\"%s\":%u", PROP_AUTH_SEQ, (unsigned int)s_auth_seq);
    /* 认证结果连着随机串一起报 —— 哈希绝不回显 */
    jb_append(&b, ",\"%s\":\"%s:%s\"", PROP_AUTH_PWD,
              s_auth_token, s_auth_result);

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

    /* 认证报文单独处理：这一条只用来核对口令，不带任何设置。
       放在门禁检查之前 —— 认证本身就是要让未认证的设备能收到的东西。 */
    cJSON *pwd = cJSON_GetObjectItemCaseSensitive(params, PROP_AUTH_PWD);
    if (cJSON_IsString(pwd) && pwd->valuestring) {
        handle_cloud_auth(pwd->valuestring);
        cJSON_Delete(root);
        return;
    }

    /* 门禁：认证过才允许执行云端下发。
       没认证就整条拒绝 —— 不是只拒某几个属性，因为改了目标温度
       和开了加热器是同一类后果。 */
    if (!cloud_write_allowed()) {
        ESP_LOGW(TAG, "云端下发未通过认证，整条拒绝");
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
    gate_load();
    ESP_LOGI(TAG, "物模型映射已就绪");
    return ESP_OK;
}

void aliyun_thing_set_digest_checker(aliyun_digest_check_t fn)
{
    s_digest_check = fn;
}

void aliyun_thing_cloud_auth_reset(void)
{
    s_cloud_authed = false;
}

bool aliyun_thing_cloud_gate_enabled(void)
{
    return s_gate_enabled;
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
