/**
 * @file task_store.c
 * @brief 任务表持久化：NVS 一条任务一个 entry。
 *
 * 为什么不放一个大 JSON：NVS 单条 entry 的值上限约 4000 字节（不能跨页），
 * 12 条任务塞不进一条。key 用 "t<id>"，删任务就是删那个 key。
 *
 * 键名用短键（ty/st/ti…）是为了省空间：一条任务约 400 字节，
 * 12 条约 5KB，NVS 分区 88KB 绰绰有余，但短键能让单条留在半页里。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "task_internal.h"

static const char *TAG = "task_store";

/** NVS 命名空间。 */
#define NVS_NS "mzt_task"

/** 一条任务序列化后的最大字节数。 */
#define TASK_JSON_MAX 512

/* ---------------------------------------------------------------- 序列化 */

/** 把一条任务写成 JSON 串。 */
static char *task_to_json(const task_t *t)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON_AddNumberToObject(root, "ty", t->type);
    cJSON_AddNumberToObject(root, "st", t->state);
    cJSON_AddStringToObject(root, "ti", t->title);
    cJSON_AddStringToObject(root, "so", t->source);
    cJSON_AddNumberToObject(root, "da", (double)t->due_at);
    cJSON_AddNumberToObject(root, "pe", t->period_sec);
    /* 动作：类型 + 目标 + 值 */
    cJSON_AddNumberToObject(root, "at", t->action.act);
    cJSON_AddNumberToObject(root, "zn", t->action.zone);
    cJSON_AddNumberToObject(root, "zv", t->action.value);
    /* 条件：源 + 方向 + 阈值 + 持续秒数 */
    cJSON_AddNumberToObject(root, "cn", t->cond.src);
    cJSON_AddNumberToObject(root, "ca", t->cond.above);
    cJSON_AddNumberToObject(root, "ct", t->cond.thr);
    cJSON_AddNumberToObject(root, "ch", t->cond.hold_sec);
    cJSON_AddNumberToObject(root, "rc", t->run_count);
    cJSON_AddNumberToObject(root, "mr", t->max_runs);
    cJSON_AddNumberToObject(root, "mg", t->min_gap_sec);
    cJSON_AddNumberToObject(root, "cr", (double)t->created_at);
    cJSON_AddNumberToObject(root, "lr", (double)t->last_run_at);
    cJSON_AddNumberToObject(root, "sc", t->step_count);
    cJSON_AddNumberToObject(root, "cp", t->cur_step);
    cJSON_AddNumberToObject(root, "gi", t->group_id);
    cJSON_AddNumberToObject(root, "po", t->pos);
    cJSON_AddNumberToObject(root, "cf", t->cond_fired);
    cJSON_AddNumberToObject(root, "dh", t->daily_hour);
    cJSON_AddNumberToObject(root, "dm", t->daily_min);
    cJSON_AddNumberToObject(root, "dy", t->day_offset);

    if (t->step_count > 0) {
        cJSON *arr = cJSON_AddArrayToObject(root, "sp");
        for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
            cJSON *s = cJSON_CreateObject();
            cJSON_AddNumberToObject(s, "a", t->steps[i].act.act);
            cJSON_AddNumberToObject(s, "z", t->steps[i].act.zone);
            cJSON_AddNumberToObject(s, "v", t->steps[i].act.value);
            cJSON_AddNumberToObject(s, "w", t->steps[i].wait_sec);
            /* ⚠️ 步骤的条件字段**必须写也得读** ——
               源项目写了没读，重启后流程步骤的温度条件全丢，变成无条件执行。 */
            cJSON_AddNumberToObject(s, "sn", t->steps[i].cond.src);
            cJSON_AddNumberToObject(s, "sa", t->steps[i].cond.above);
            cJSON_AddNumberToObject(s, "th", t->steps[i].cond.thr);
            cJSON_AddItemToArray(arr, s);
        }
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json != NULL && strlen(json) >= TASK_JSON_MAX) {
        /* 超长说明哪里写坏了 —— 宁可不存，也不能存进去一个半截的 JSON */
        ESP_LOGE(TAG, "任务 %u 的 JSON 超长（%u 字节），不存",
                 (unsigned)t->id, (unsigned)strlen(json));
        free(json);
        return NULL;
    }
    return json;
}

/* ---------------------------------------------------------------- 反序列化 */

/** 从 JSON 串还原一条任务。 */
static bool task_from_json(const char *json, task_t *t)
{
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        return false;
    }
    memset(t, 0, sizeof(*t));
    /* 0xFF = 「不用每天几点」—— 老记录没这个字段，别把 0 当成「每天 0 点」 */
    t->daily_hour = 0xFF;
    t->daily_min = 0xFF;

    cJSON *v;
#define GET_NUM(key, dst)                   \
    do {                                    \
        v = cJSON_GetObjectItem(root, key); \
        if (cJSON_IsNumber(v)) {            \
            (dst) = (int32_t)v->valuedouble;\
        }                                   \
    } while (0)
/* 时间戳是 64 位 */
#define GET_NUM64(key, dst)                 \
    do {                                    \
        v = cJSON_GetObjectItem(root, key); \
        if (cJSON_IsNumber(v)) {            \
            (dst) = (int64_t)v->valuedouble;\
        }                                   \
    } while (0)

    GET_NUM("ty", t->type);
    GET_NUM("st", t->state);
    GET_NUM("pe", t->period_sec);
    GET_NUM("at", t->action.act);
    GET_NUM("zn", t->action.zone);
    GET_NUM("zv", t->action.value);
    GET_NUM("cn", t->cond.src);
    GET_NUM("ca", t->cond.above);
    GET_NUM("ch", t->cond.hold_sec);
    GET_NUM("rc", t->run_count);
    GET_NUM("mr", t->max_runs);
    GET_NUM("mg", t->min_gap_sec);
    GET_NUM("sc", t->step_count);
    GET_NUM("cp", t->cur_step);
    GET_NUM("gi", t->group_id);
    GET_NUM("cf", t->cond_fired);
    GET_NUM("dh", t->daily_hour);
    GET_NUM("dm", t->daily_min);
    GET_NUM64("da", t->due_at);
    GET_NUM64("cr", t->created_at);
    GET_NUM64("lr", t->last_run_at);
#undef GET_NUM
#undef GET_NUM64

    /* 条件阈值是浮点：单独取，别走整数宏 */
    v = cJSON_GetObjectItem(root, "ct");
    if (cJSON_IsNumber(v)) {
        t->cond.thr = (float)v->valuedouble;
    }

    /* 位置号：老记录没这个字段 → 0（排序时靠「编号大的在前」兜底） */
    v = cJSON_GetObjectItem(root, "po");
    if (cJSON_IsNumber(v) && v->valuedouble > 0) {
        t->pos = (uint32_t)v->valuedouble;
    }

    /* 推迟几天：老记录没这个字段 → 0（「下一个该时刻」） */
    v = cJSON_GetObjectItem(root, "dy");
    if (cJSON_IsNumber(v) && v->valuedouble > 0) {
        t->day_offset = (uint8_t)(v->valuedouble > 255 ? 255 : v->valuedouble);
    }

    v = cJSON_GetObjectItem(root, "ti");
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        snprintf(t->title, sizeof(t->title), "%s", v->valuestring);
    }
    v = cJSON_GetObjectItem(root, "so");
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        snprintf(t->source, sizeof(t->source), "%s", v->valuestring);
    }

    cJSON *arr = cJSON_GetObjectItem(root, "sp");
    if (cJSON_IsArray(arr)) {
        int n = 0;
        cJSON *s = NULL;
        cJSON_ArrayForEach(s, arr) {
            if (n >= TASK_STEP_MAX) {
                break;
            }
            cJSON *a = cJSON_GetObjectItem(s, "a");
            cJSON *z = cJSON_GetObjectItem(s, "z");
            cJSON *val = cJSON_GetObjectItem(s, "v");
            cJSON *w = cJSON_GetObjectItem(s, "w");
            cJSON *sn = cJSON_GetObjectItem(s, "sn");
            cJSON *sa = cJSON_GetObjectItem(s, "sa");
            cJSON *th = cJSON_GetObjectItem(s, "th");
            if (cJSON_IsNumber(a)) {
                t->steps[n].act.act = (uint8_t)a->valuedouble;
            }
            if (cJSON_IsNumber(z)) {
                t->steps[n].act.zone = (int32_t)z->valuedouble;
            }
            if (cJSON_IsNumber(val)) {
                t->steps[n].act.value = (int32_t)val->valuedouble;
            }
            if (cJSON_IsNumber(w)) {
                t->steps[n].wait_sec = (int32_t)w->valuedouble;
            }
            /* ⚠️ 步骤的条件字段：源项目**没读**这三个字段，
               重启后流程步骤的温度条件全丢，变成无条件执行。 */
            if (cJSON_IsNumber(sn)) {
                t->steps[n].cond.src = (uint8_t)sn->valuedouble;
            }
            if (cJSON_IsNumber(sa)) {
                t->steps[n].cond.above = (uint8_t)(sa->valuedouble != 0);
            }
            if (cJSON_IsNumber(th)) {
                t->steps[n].cond.thr = (float)th->valuedouble;
            }
            n++;
        }
        if (n < t->step_count) {
            t->step_count = (uint8_t)n;
        }
    }

    cJSON_Delete(root);
    return true;
}

/* ---------------------------------------------------------------- NVS 读写 */

/** entry 的 key 形如 "t123" —— 取其中的数字当任务编号。 */
static bool key_to_id(const char *key, uint32_t *out_id)
{
    if (key == NULL || key[0] != 't' || key[1] == '\0') {
        return false;
    }
    uint32_t id = 0;
    for (const char *p = key + 1; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        id = id * 10 + (uint32_t)(*p - '0');
    }
    *out_id = id;
    return true;
}

/** 写一条任务到 NVS。 */
esp_err_t task_store_save(const task_t *t)
{
    if (t == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    char *json = task_to_json(t);
    if (json == NULL) {
        return ESP_FAIL;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        free(json);
        return err;
    }
    char key[16];
    snprintf(key, sizeof(key), "t%u", (unsigned)t->id);
    err = nvs_set_str(h, key, json);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    free(json);
    return err;
}

/** 从 NVS 删掉一条任务。 */
esp_err_t task_store_remove(uint32_t id)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    char key[16];
    snprintf(key, sizeof(key), "t%u", (unsigned)id);
    err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/**
 * @brief 从 NVS 把任务表读回来。
 *
 * ⚠️ **NVS 的 entry 遍历顺序 ≠ 写入顺序**，加载完必须按 id 排序，
 * 否则任务栏的顺序每次重启都不一样。
 */
esp_err_t task_store_load(task_t *out, int max, int *out_count)
{
    if (out == NULL || max <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return ESP_ERR_NOT_FOUND; /* 没有就是没有，不是错误 */
    }

    int count = 0;
    nvs_iterator_t it = NULL;
    esp_err_t iter_ret = nvs_entry_find_in_handle(h, NVS_TYPE_STR, &it);
    while (iter_ret == ESP_OK && it != NULL) {
        nvs_entry_info_t info;
        if (nvs_entry_info(it, &info) != ESP_OK) {
            break;
        }
        uint32_t id = 0;
        if (!key_to_id(info.key, &id) || count >= max) {
            iter_ret = nvs_entry_next(&it);
            continue;
        }
        size_t len = 0;
        if (nvs_get_str(h, info.key, NULL, &len) != ESP_OK || len == 0 || len > TASK_JSON_MAX) {
            iter_ret = nvs_entry_next(&it);
            continue;
        }
        char *buf = malloc(len);
        if (buf == NULL) {
            break;
        }
        if (nvs_get_str(h, info.key, buf, &len) == ESP_OK) {
            task_t tmp;
            if (task_from_json(buf, &tmp)) {
                tmp.id = id;
                out[count++] = tmp;
            } else {
                ESP_LOGW(TAG, "任务 %u 的记录读不出来，跳过", (unsigned)id);
            }
        }
        free(buf);
        iter_ret = nvs_entry_next(&it);
    }
    if (it != NULL) {
        nvs_release_iterator(it);
    }
    nvs_close(h);

    /* 按 id 排序：NVS 的遍历顺序不是写入顺序 */
    for (int i = 1; i < count; i++) {
        task_t key = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].id > key.id) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = key;
    }

    *out_count = count;
    ESP_LOGI(TAG, "从 NVS 读回 %d 条任务", count);
    return ESP_OK;
}

/**
 * @brief 清掉整个命名空间（恢复出厂时用）。
 *
 * 任务键是动态的 `t<id>`，没法在 factory_reset 的静态擦除表里逐条列出来，
 * 所以由这个函数整片擦。
 */
esp_err_t task_store_erase_all(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(h);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    ESP_LOGI(TAG, "已清空任务表");
    return err;
}
