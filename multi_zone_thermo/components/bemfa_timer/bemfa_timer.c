/*
 * bemfa_timer —— 巴法云定时任务同步实现
 *
 * 数据流：云端定时表 ←→ 本地 scheduler 任务表。
 * 本地表是云端表的镜像，任何一端改了，另一端在 60 秒内跟上。
 *
 * 云端定时到点执行时下发的是纯 "on" / "off"（不带模式与温度），
 * 那条路径由 main 处理，本组件不碰。
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "bemfa_timer.h"
#include "scheduler.h"

#define TAG "bemfa_timer"

/* 巴法云定时接口（文档：https://cloud.bemfa.com/docs/src/api_time.html） */
#define API_BASE       "https://apis.bemfa.com/vb/delay/v1"
#define API_TYPE_MQTT  1              /* type：1=MQTT 设备 */

#define SYNC_INTERVAL_MS  60000       /* 轮询周期：60 秒 */
/* 网络超时。给得宽一点：连接慢的时候宁可多等，
   也不要中途放弃（中途放弃会踩 lwIP 那个 select 信号量的坑） */
#define HTTP_TIMEOUT_MS   20000
#define RESP_SIZE          3072       /* 定时列表的响应放得下 16 条 */
#define MAX_CLOUD_TASKS    16

/** 网页发来的请求类型 */
typedef enum {
    OP_ADD,        /**< 新增一条定时 */
    OP_DEL,        /**< 删除一条定时 */
    OP_ENABLE,     /**< 启用或停用一条定时 */
} op_kind_t;

/** 网页发来的请求 */
typedef struct {
    op_kind_t    kind;
    sched_task_t task;    /**< OP_ADD 用 */
    int          index;   /**< OP_DEL / OP_ENABLE 用 */
    bool         enabled; /**< OP_ENABLE 用 */
    QueueHandle_t resp_q; /**< 处理完把结果发到这里 */
} op_req_t;

/** 处理结果 */
typedef struct {
    esp_err_t err;
} op_resp_t;

/** 云端的一条定时 */
typedef struct {
    int32_t id;         /**< 云端定时 ID */
    bool    enabled;    /**< status：1 启用，0 停用 */
    bool    on;         /**< msg：true=开机(on)，false=关机(off) */
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t days;       /**< 星期位掩码 */
} cloud_task_t;

static char s_key[40];
static char s_topic[64];
static bool s_ready;
static bool s_started;
static SemaphoreHandle_t s_lock;

/* 「外网是否可用」的判断函数（由 main 注入） */
static bool (*s_online_check)(void);

/* 请求队列：网页把「加/删/启停定时」丢进来，同步任务统一处理。
   所有 HTTPS 请求都在同步任务里发 —— TLS 握手要占好几 KB 栈，
   放在 httpd 处理器的栈上会溢出。 */
static QueueHandle_t s_req_q;

/* HTTP 响应缓冲：静态分配，别放栈上（网页处理器的栈不宽裕） */
static char s_resp[RESP_SIZE];

/**
 * 取组件锁（第一次调用时创建）。
 *
 * @return true 拿到锁
 */
static bool lock(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return false;
        }
    }
    return xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE;
}

/** 释放组件锁 */
static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

/**
 * 调一次巴法云定时接口。
 *
 * @param path 接口路径与查询串，如 "/timeList?openID=..&topicID=..&type=1"
 * @param body POST 的 JSON 请求体；NULL 表示 GET
 * @return ESP_OK 请求完成（业务是否成功看返回体的 code）
 */
static esp_err_t http_call(const char *path, const char *body)
{
    char url[192];
    snprintf(url, sizeof(url), "%s%s", API_BASE, path);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = body ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = HTTP_TIMEOUT_MS,
        /* keep-alive 会多走一条 select 路径（探测对端是否已关闭），
           这里用不到，少一条路径少一份风险 */
        .keep_alive_enable = false,
        /* 证书包已在 sdkconfig 里打开（CONFIG_MBEDTLS_CERTIFICATE_BUNDLE），
           请求里带私钥，必须走 HTTPS 校验证书 */
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        ESP_LOGE(TAG, "HTTP 客户端创建失败");
        return ESP_FAIL;
    }

    esp_http_client_set_header(c, "Content-Type", "application/json");

    /* open() 的第二个参数就是 Content-Length —— 必须传真实长度，
       传 0 的话 body 一个字节都发不出去（服务器收到空请求，报「参数错误」）。
       之后还得自己 write 一次把 body 送出去。 */
    int body_len = body ? (int)strlen(body) : 0;
    esp_err_t err = esp_http_client_open(c, body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "请求 %s 失败: %s", path, esp_err_to_name(err));
        goto done;
    }

    if (body_len > 0) {
        int wlen = esp_http_client_write(c, body, body_len);
        if (wlen != body_len) {
            ESP_LOGE(TAG, "发送 %s 请求体失败: %d/%d", path, wlen, body_len);
            err = ESP_FAIL;
            goto done;
        }
    }

    int hdr = esp_http_client_fetch_headers(c);
    if (hdr < 0) {
        ESP_LOGE(TAG, "读取 %s 响应头失败", path);
        err = ESP_FAIL;
        goto done;
    }

    int len = esp_http_client_read_response(c, s_resp, sizeof(s_resp) - 1);
    if (len < 0) {
        ESP_LOGE(TAG, "读取 %s 响应体失败", path);
        err = ESP_FAIL;
        goto done;
    }
    s_resp[len] = '\0';

done:
    esp_http_client_cleanup(c);
    return err;
}

/**
 * 判断返回体的 code 是否为 0（巴法云的成功标志）。
 *
 * @param json 返回体
 * @return true 成功
 */
static bool resp_ok(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        return false;
    }
    cJSON *code = cJSON_GetObjectItem(root, "code");
    bool ok = cJSON_IsNumber(code) && code->valueint == 0;
    cJSON_Delete(root);
    return ok;
}

/**
 * 把星期数组（0=周日）转成位掩码。
 *
 * @param week   cJSON 数组
 * @param out    输出的位掩码
 * @return true 至少有一天
 */
static bool week_to_days(cJSON *week, uint8_t *out)
{
    uint8_t days = 0;
    if (!cJSON_IsArray(week)) {
        return false;
    }
    cJSON *d;
    cJSON_ArrayForEach(d, week) {
        if (cJSON_IsNumber(d) && d->valueint >= 0 && d->valueint <= 6) {
            days |= (uint8_t)(1u << d->valueint);
        }
    }
    if (days == 0) {
        return false;
    }
    *out = days;
    return true;
}

/**
 * 把位掩码转成星期数组的 JSON 片段，如 "[0,1,2,3,4,5,6]"。
 *
 * @param days   位掩码
 * @param out    输出缓冲
 * @param size   缓冲大小
 */
static void days_to_week(uint8_t days, char *out, size_t size)
{
    char buf[64];
    int n = 0;
    for (int d = 0; d < 7; d++) {
        if (days & (1u << d)) {
            n += snprintf(buf + n, sizeof(buf) - n, "%s%d", n ? "," : "", d);
        }
    }
    snprintf(out, size, "[%s]", buf);
}

/**
 * 拉取云端定时列表。
 *
 * @param out    输出数组
 * @param max    数组容量
 * @param count  实际条数
 * @return ESP_OK 成功（云端无定时也是成功）
 */
static esp_err_t fetch_cloud_tasks(cloud_task_t *out, int max, int *count)
{
    char path[224];
    snprintf(path, sizeof(path), "/timeList?openID=%s&topicID=%s&type=%d",
             s_key, s_topic, API_TYPE_MQTT);

    if (http_call(path, NULL) != ESP_OK) {
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(s_resp);
    if (root == NULL) {
        ESP_LOGE(TAG, "定时列表解析失败");
        return ESP_FAIL;
    }

    cJSON *data = cJSON_GetObjectItem(root, "data");
    cJSON *arr = data ? cJSON_GetObjectItem(data, "data") : NULL;
    cJSON *code = cJSON_GetObjectItem(root, "code");
    if (!cJSON_IsNumber(code) || code->valueint != 0) {
        ESP_LOGE(TAG, "拉定时列表失败: %s", s_resp);
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    int n = 0;
    if (cJSON_IsArray(arr)) {
        cJSON *it;
        cJSON_ArrayForEach(it, arr) {
            if (n >= max) {
                ESP_LOGW(TAG, "云端定时超过 %d 条，多余的先不管", max);
                break;
            }
            cJSON *id = cJSON_GetObjectItem(it, "id");
            cJSON *status = cJSON_GetObjectItem(it, "status");
            cJSON *time = cJSON_GetObjectItem(it, "time");
            cJSON *msg = cJSON_GetObjectItem(it, "msg");
            cJSON *week = cJSON_GetObjectItem(it, "week");

            if (!cJSON_IsNumber(id) || !cJSON_IsString(time) || !cJSON_IsString(msg)) {
                continue;
            }
            /* 010 温控器的定时内容只有开机(on)与关机(off)两种 */
            bool on;
            if (strcmp(msg->valuestring, "on") == 0) {
                on = true;
            } else if (strcmp(msg->valuestring, "off") == 0) {
                on = false;
            } else {
                ESP_LOGW(TAG, "云端定时 %d 的内容 [%s] 不认识，跳过", id->valueint, msg->valuestring);
                continue;
            }

            int h = 0, m = 0, sec = 0;
            if (sscanf(time->valuestring, "%d:%d:%d", &h, &m, &sec) != 3 ||
                h > 23 || m > 59 || sec > 59) {
                ESP_LOGW(TAG, "云端定时 %d 的时间 [%s] 不合法，跳过", id->valueint, time->valuestring);
                continue;
            }

            uint8_t days = 0;
            if (!week_to_days(week, &days)) {
                ESP_LOGW(TAG, "云端定时 %d 没有星期信息，跳过", id->valueint);
                continue;
            }

            out[n].id = (int32_t)id->valueint;
            out[n].enabled = cJSON_IsNumber(status) && status->valueint == 1;
            out[n].on = on;
            out[n].hour = (uint8_t)h;
            out[n].minute = (uint8_t)m;
            out[n].second = (uint8_t)sec;
            out[n].days = days;
            n++;
        }
    }

    cJSON_Delete(root);
    *count = n;
    return ESP_OK;
}

/**
 * 判断两条定时的时间与内容是否相同（云端与本地对不上号时用来认领）。
 *
 * @param a 一条
 * @param b 另一条
 * @return true 相同
 */
static bool same_task(const sched_task_t *a, const cloud_task_t *b)
{
    return a->on == b->on && a->hour == b->hour && a->minute == b->minute &&
           a->second == b->second && a->days == b->days;
}

/**
 * 在云端列表里找一条与本地任务相同的定时，返回它的 ID。
 *
 * addTime 接口不回 ID，只能推完之后再拉一次列表按内容认领。
 *
 * @param task 本地任务
 * @param id   输出的云端 ID（找不到时为 0）
 * @return ESP_OK 找到了
 */
static esp_err_t find_cloud_id(const sched_task_t *task, int32_t *id)
{
    cloud_task_t cloud[MAX_CLOUD_TASKS];
    int n = 0;
    if (fetch_cloud_tasks(cloud, MAX_CLOUD_TASKS, &n) != ESP_OK) {
        return ESP_FAIL;
    }

    /* 已经被别的本地任务占用的 ID 不认领，避免两条本地任务指向同一条云端定时 */
    sched_task_t local[SCHED_MAX_TASKS];
    int ln = scheduler_get_tasks(local, SCHED_MAX_TASKS);
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < ln; j++) {
            if (local[j].cloud_id == cloud[i].id) {
                cloud[i].id = 0;
                break;
            }
        }
    }

    for (int i = 0; i < n; i++) {
        if (cloud[i].id != 0 && same_task(task, &cloud[i])) {
            *id = cloud[i].id;
            return ESP_OK;
        }
    }
    *id = 0;
    return ESP_ERR_NOT_FOUND;
}

/**
 * 把一条定时推到云端。
 *
 * @param task         定时内容
 * @param out_cloud_id 输出的云端 ID（没认领时为 0）
 * @param claim_id     是否立刻再拉一次列表认领云端 ID。
 *                     `addTime` 不回 ID，认领要额外发一次 HTTPS（约 5 秒），
 *                     网页添加时要等这个结果，所以传 false —— 由紧随其后的
 *                     后台同步去认领，网页不必干等。
 * @return ESP_OK 推送成功
 */
static esp_err_t push_add(const sched_task_t *task, int32_t *out_cloud_id, bool claim_id)
{
    char week[32];
    days_to_week(task->days, week, sizeof(week));

    char body[320];
    snprintf(body, sizeof(body),
             "{\"time\":\"%02d:%02d:%02d\",\"openID\":\"%s\",\"topicID\":\"%s\","
             "\"type\":%d,\"msg\":\"%s\",\"week\":%s}",
             task->hour, task->minute, task->second, s_key, s_topic,
             API_TYPE_MQTT, task->on ? "on" : "off", week);

    if (http_call("/addTime", body) != ESP_OK) {
        return ESP_FAIL;
    }
    if (!resp_ok(s_resp)) {
        ESP_LOGE(TAG, "云端添加定时失败: %s", s_resp);
        return ESP_FAIL;
    }

    int32_t id = 0;
    if (claim_id) {
        if (find_cloud_id(task, &id) == ESP_OK) {
            ESP_LOGI(TAG, "云端已添加定时 %02d:%02d:%02d → %s，ID %" PRId32,
                     task->hour, task->minute, task->second, task->on ? "开机" : "关机", id);
        } else {
            ESP_LOGW(TAG, "云端已添加定时，但没认领到 ID（下次同步会补上）");
        }
    } else {
        ESP_LOGI(TAG, "云端已添加定时 %02d:%02d:%02d → %s，ID 待后台同步认领",
                 task->hour, task->minute, task->second, task->on ? "开机" : "关机");
    }
    *out_cloud_id = id;
    return ESP_OK;
}

/**
 * 从云端删掉一条定时。
 *
 * @param cloud_id 云端定时 ID
 * @return ESP_OK 成功
 */
static esp_err_t push_delete(int32_t cloud_id)
{
    char body[192];
    snprintf(body, sizeof(body),
             "{\"openID\":\"%s\",\"topicID\":\"%s\",\"type\":%d,\"id\":%" PRId32 "}",
             s_key, s_topic, API_TYPE_MQTT, cloud_id);

    if (http_call("/deleteTime", body) != ESP_OK) {
        return ESP_FAIL;
    }
    if (!resp_ok(s_resp)) {
        ESP_LOGE(TAG, "云端删除定时失败: %s", s_resp);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "云端已删除定时 %" PRId32, cloud_id);
    return ESP_OK;
}

/**
 * 启用或停用云端的一条定时。
 *
 * @param cloud_id 云端定时 ID
 * @param enabled  true 启用，false 停用
 * @return ESP_OK 成功
 */
static esp_err_t push_enable(int32_t cloud_id, bool enabled)
{
    char body[192];
    snprintf(body, sizeof(body),
             "{\"openID\":\"%s\",\"topicID\":\"%s\",\"type\":%d,\"id\":%" PRId32 "}",
             s_key, s_topic, API_TYPE_MQTT, cloud_id);

    const char *path = enabled ? "/enableTime" : "/disableTime";
    if (http_call(path, body) != ESP_OK) {
        return ESP_FAIL;
    }
    if (!resp_ok(s_resp)) {
        ESP_LOGE(TAG, "云端%s定时失败: %s", enabled ? "启用" : "停用", s_resp);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "云端定时 %" PRId32 " 已%s", cloud_id, enabled ? "启用" : "停用");
    return ESP_OK;
}

void bemfa_timer_set_online_check(bool (*fn)(void))
{
    s_online_check = fn;
}

/** 外网是否可用（没设判断函数时一律当作可用） */
static bool online(void)
{
    return s_online_check ? s_online_check() : true;
}

esp_err_t bemfa_timer_set_credentials(const char *private_key, const char *topic)
{
    if (private_key == NULL || topic == NULL || private_key[0] == '\0' || topic[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(s_key, sizeof(s_key), "%s", private_key);
    snprintf(s_topic, sizeof(s_topic), "%s", topic);
    s_ready = true;
    ESP_LOGI(TAG, "巴法云定时同步就绪，主题 %s", s_topic);
    return ESP_OK;
}

/**
 * 与云端对齐一次。
 *
 * 云端 → 本地：云端多出来的加进来，本地少掉的（APP 删了）删掉。
 * 本地 → 云端：本地还没推上去的（cloud_id 为 0）补推。
 *
 * 调用方必须已持有组件锁。
 *
 * @return ESP_OK 成功
 */
static esp_err_t sync_locked(void)
{
    cloud_task_t cloud[MAX_CLOUD_TASKS];
    int n = 0;
    if (fetch_cloud_tasks(cloud, MAX_CLOUD_TASKS, &n) != ESP_OK) {
        return ESP_FAIL;   /* 网络不通：保留本地表，等下轮再说 */
    }

    sched_task_t local[SCHED_MAX_TASKS];
    int ln = scheduler_get_tasks(local, SCHED_MAX_TASKS);

    /* 云端 → 本地 */
    for (int i = 0; i < n; i++) {
        int hit = -1;
        /* 先按云端 ID 找 */
        for (int j = 0; j < ln; j++) {
            if (local[j].cloud_id == cloud[i].id) {
                hit = j;
                break;
            }
        }
        /* 找不到就按内容找：本地这条可能就是「推上去了但没记住 ID」的那条 */
        if (hit < 0) {
            for (int j = 0; j < ln; j++) {
                if (local[j].cloud_id == 0 && same_task(&local[j], &cloud[i])) {
                    hit = j;
                    break;
                }
            }
        }

        if (hit >= 0) {
            sched_task_t t = local[hit];
            t.cloud_id = cloud[i].id;
            t.on = cloud[i].on;
            t.hour = cloud[i].hour;
            t.minute = cloud[i].minute;
            t.second = cloud[i].second;
            t.days = cloud[i].days;
            t.enabled = cloud[i].enabled;
            if (memcmp(&t, &local[hit], sizeof(t)) != 0) {
                scheduler_update_task(hit, &t);
                ESP_LOGI(TAG, "同步：本地定时 %d 按云端更新", hit);
            }
        } else {
            /* 云端有、本地没有：APP 里加的 */
            sched_task_t t = {
                .on = cloud[i].on,
                .hour = cloud[i].hour,
                .minute = cloud[i].minute,
                .second = cloud[i].second,
                .days = cloud[i].days,
                .enabled = cloud[i].enabled,
                .cloud_id = cloud[i].id,
            };
            if (scheduler_add_task(&t) == ESP_OK) {
                ESP_LOGI(TAG, "同步：云端新增的定时 %02d:%02d:%02d → %s 已加入本地",
                         t.hour, t.minute, t.second, t.on ? "开机" : "关机");
            }
        }
    }

    /* 本地 → 云端：还没推上去的补推 */
    ln = scheduler_get_tasks(local, SCHED_MAX_TASKS);
    for (int j = 0; j < ln; j++) {
        if (local[j].cloud_id != 0) {
            continue;
        }
        int32_t id = 0;
        if (push_add(&local[j], &id, true) == ESP_OK && id != 0) {
            sched_task_t t = local[j];
            t.cloud_id = id;
            scheduler_update_task(j, &t);
            ESP_LOGI(TAG, "同步：本地定时 %d 已补推到云端，ID %" PRId32, j, id);
            /* 把刚推上去的这条也算进云端列表里 —— 下面的「云端已删除」检查
               用的是这一轮开始前拉下来的那份列表，不补进去的话，
               刚推上去的定时会被自己判定成「APP 已删除」而立刻删掉。 */
            if (n < MAX_CLOUD_TASKS) {
                cloud[n].id = id;
                cloud[n].enabled = local[j].enabled;
                cloud[n].on = local[j].on;
                cloud[n].hour = local[j].hour;
                cloud[n].minute = local[j].minute;
                cloud[n].second = local[j].second;
                cloud[n].days = local[j].days;
                n++;
            }
        }
    }

    /* 本地有、云端没了：APP 里删掉的 */
    ln = scheduler_get_tasks(local, SCHED_MAX_TASKS);
    for (int j = ln - 1; j >= 0; j--) {
        if (local[j].cloud_id == 0) {
            continue;
        }
        bool found = false;
        for (int i = 0; i < n; i++) {
            if (cloud[i].id == local[j].cloud_id) {
                found = true;
                break;
            }
        }
        if (!found) {
            ESP_LOGI(TAG, "同步：云端已删除的定时 %02d:%02d:%02d 已从本地移除",
                     local[j].hour, local[j].minute, local[j].second);
            scheduler_remove_task(j);
        }
    }

    return ESP_OK;
}

/**
 * 新增一条定时（内部实现）：先推云端，再落到本地。
 *
 * @param task 定时内容
 * @return ESP_OK 成功
 */
static esp_err_t add_impl(const sched_task_t *task)
{
    sched_task_t t = *task;
    t.cloud_id = 0;

    int32_t id = 0;
    if (!online()) {
        /* 外网不通：只记本地，等联网后由同步任务补推 */
        ESP_LOGW(TAG, "外网不通，先记在本地，等联网后补推");
    } else if (push_add(&t, &id, false) != ESP_OK) {
        /* 云端推不上去：仍然落到本地，等网络好了由同步任务补推 */
        ESP_LOGW(TAG, "云端添加失败，先记在本地，等联网后补推");
    } else {
        t.cloud_id = id;
    }

    return scheduler_add_task(&t);
}

/**
 * 删除一条定时（内部实现）：先删云端，成功后才删本地。
 *
 * @param index 本地任务序号
 * @return ESP_OK 成功
 */
static esp_err_t remove_impl(int index)
{
    sched_task_t local[SCHED_MAX_TASKS];
    int ln = scheduler_get_tasks(local, SCHED_MAX_TASKS);
    if (index < 0 || index >= ln) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 先删云端：顺序反了的话，本地删了云端还在，同步时会被当成 APP 新加的又加回来 */
    int32_t cloud_id = local[index].cloud_id;
    if (cloud_id == 0 && online()) {
        /* 没记住 ID：可能是推上去了但没认领到，按内容找一下 */
        int32_t found = 0;
        if (find_cloud_id(&local[index], &found) == ESP_OK) {
            cloud_id = found;
        }
    }
    if (cloud_id != 0) {
        if (!online()) {
            return ESP_FAIL;   /* 外网不通，删不掉云端那条，先不动本地 */
        }
        if (push_delete(cloud_id) != ESP_OK) {
            return ESP_FAIL;   /* 云端删不掉就不动本地，保持两边一致 */
        }
    }

    return scheduler_remove_task(index);
}

/**
 * 启用或停用一条定时（内部实现）：先改云端，成功后才改本地。
 *
 * @param index   本地任务序号
 * @param enabled true 启用，false 停用
 * @return ESP_OK 成功
 */
static esp_err_t enable_impl(int index, bool enabled)
{
    sched_task_t local[SCHED_MAX_TASKS];
    int ln = scheduler_get_tasks(local, SCHED_MAX_TASKS);
    if (index < 0 || index >= ln) {
        return ESP_ERR_INVALID_ARG;
    }

    int32_t cloud_id = local[index].cloud_id;
    if (cloud_id == 0 && online()) {
        int32_t found = 0;
        if (find_cloud_id(&local[index], &found) == ESP_OK) {
            cloud_id = found;
        }
    }
    if (cloud_id != 0) {
        if (!online()) {
            return ESP_FAIL;   /* 外网不通，云端改不了，先不动本地 */
        }
        if (push_enable(cloud_id, enabled) != ESP_OK) {
            return ESP_FAIL;
        }
    }

    return scheduler_set_enabled(index, enabled);
}

/**
 * 把请求交给同步任务，等它处理完。
 *
 * @param req 请求
 * @return 处理结果
 */
static esp_err_t submit(const op_req_t *req)
{
    if (s_req_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    QueueHandle_t rq = xQueueCreate(1, sizeof(op_resp_t));
    if (rq == NULL) {
        return ESP_FAIL;
    }

    op_req_t r = *req;
    r.resp_q = rq;
    if (xQueueSend(s_req_q, &r, pdMS_TO_TICKS(2000)) != pdTRUE) {
        /* 请求没送出去，队列没人接手，自己删 */
        vQueueDelete(rq);
        return ESP_FAIL;
    }

    /* 入队成功后队列的所有权归同步任务：它回完结果自己删。
       这里绝对不能删 —— 两边都删就是二次释放，会把堆元数据搞坏，
       表现为 tlsf_free 断言后整片复位（实际踩过）。
       即使下面超时返回，队列也由同步任务收尾，不会泄漏。 */
    op_resp_t resp;
    if (xQueueReceive(rq, &resp, pdMS_TO_TICKS(30000)) != pdTRUE) {
        /* 处理请求要发 HTTPS，30 秒还没回来说明网络有问题 */
        return ESP_FAIL;
    }
    return resp.err;
}

esp_err_t bemfa_timer_add(const sched_task_t *task)
{
    if (task == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    op_req_t req = { .kind = OP_ADD, .task = *task };
    return submit(&req);
}

esp_err_t bemfa_timer_remove(int index)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    op_req_t req = { .kind = OP_DEL, .index = index };
    return submit(&req);
}

esp_err_t bemfa_timer_set_enabled(int index, bool enabled)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    op_req_t req = { .kind = OP_ENABLE, .index = index, .enabled = enabled };
    return submit(&req);
}

/**
 * 同步任务：处理网页请求 + 每 60 秒与云端对一次。
 *
 * 所有 HTTPS 请求都在这个任务里发 —— 它的栈要够 TLS 握手用。
 *
 * @param arg 未用
 */
static void sync_task(void *arg)
{
    (void)arg;
    TickType_t last_sync = xTaskGetTickCount();

    while (1) {
        op_req_t req;
        /* 等请求：最多等 1 秒，等不到就去看看要不要做周期同步 */
        if (xQueueReceive(s_req_q, &req, pdMS_TO_TICKS(1000)) == pdTRUE) {
            op_resp_t resp = { .err = ESP_OK };
            switch (req.kind) {
            case OP_ADD:
                resp.err = add_impl(&req.task);
                break;
            case OP_DEL:
                resp.err = remove_impl(req.index);
                break;
            case OP_ENABLE:
                resp.err = enable_impl(req.index, req.enabled);
                break;
            default:
                resp.err = ESP_FAIL;
                break;
            }
            xQueueSend(req.resp_q, &resp, pdMS_TO_TICKS(1000));
            vQueueDelete(req.resp_q);

            /* 网页刚加的定时还没认领云端 ID（addTime 不回 ID）。
               趁网页已经拿到结果，立刻补一次同步把 ID 认领回来 ——
               这次 HTTPS 在后台跑，网页不用等，所以不拖慢添加操作；
               不补的话网页上会一直显示「未同步」直到下一轮周期同步（最长 60 秒）。 */
            if (req.kind == OP_ADD && resp.err == ESP_OK && s_ready && online()) {
                if (lock()) {
                    sync_locked();
                    unlock();
                    last_sync = xTaskGetTickCount();
                }
            }
        }

        /* 周期同步：外网不通时不发请求 ——
           连接中途失败会踩 lwIP 的 select 信号量坑（esp-idf issue #242 / #14957） */
        TickType_t now = xTaskGetTickCount();
        if (now - last_sync >= pdMS_TO_TICKS(SYNC_INTERVAL_MS)) {
            last_sync = now;
            if (s_ready && online()) {
                if (!lock()) {
                    ESP_LOGE(TAG, "取锁失败");
                } else {
                    sync_locked();
                    unlock();
                }
            }
        }
    }
}

esp_err_t bemfa_timer_start(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!lock()) {
        return ESP_FAIL;
    }
    if (s_started) {
        unlock();
        return ESP_OK;   /* WiFi 重连会再调一次，别起第二个任务 */
    }

    s_req_q = xQueueCreate(8, sizeof(op_req_t));
    if (s_req_q == NULL) {
        unlock();
        ESP_LOGE(TAG, "请求队列创建失败");
        return ESP_FAIL;
    }

    /* 栈要够 TLS 握手用：握手在调用方的栈上跑，4096 会溢出 */
    BaseType_t ok = xTaskCreate(sync_task, "bemfa_timer", 8192, NULL, 3, NULL);
    if (ok == pdPASS) {
        s_started = true;
    }
    unlock();
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "同步任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "定时同步任务已启动，每 %d 秒对一次", SYNC_INTERVAL_MS / 1000);
    return ESP_OK;
}
