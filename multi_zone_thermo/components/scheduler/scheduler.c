/*
 * scheduler —— 定时任务与网络对时
 *
 * 定时任务存在 NVS（命名空间 mzt_sched），掉电不丢。
 * 检查任务每秒跑一次：时间对上、星期命中、时分秒相等时触发一次，
 * 触发动作是整机开关（zone_ctrl_set_power）。
 */

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "scheduler.h"
#include "zone_ctrl.h"

#define TAG "scheduler"

/* 持久化用的 NVS 位置：与温控设定（mzt_ctrl）分开 */
#define SCHED_NVS_NAMESPACE "mzt_sched"
#define SCHED_NVS_KEY       "tasks"

/* 时间快照的 NVS 位置：与定时表分开，存的是 epoch 秒 */
#define TIME_NVS_NAMESPACE  "mzt_time"
#define TIME_NVS_KEY        "epoch"

/* 检查周期：1 秒。定时精度就是秒级（与云端 App 一致） */
#define SCHED_CHECK_INTERVAL_MS 1000

/* 多久把时间存一次 NVS。存得越勤，按 EN 重启后时间越准，但 NVS 磨损越快：
   10 万次擦写上限下，10 分钟一次约能用 2 年。 */
#define TIME_SAVE_INTERVAL_MS (10 * 60 * 1000)

/* SNTP 服务器：国内可达，做一台挂掉还有另一台 */
static const char *s_sntp_servers[] = {
    "ntp.aliyun.com",
    "cn.pool.ntp.org",
};

/** 存进 NVS 的定时任务表 */
typedef struct {
    uint8_t      count;                 /**< 实际条数 */
    sched_task_t tasks[SCHED_MAX_TASKS];
} sched_store_t;

static sched_task_t s_tasks[SCHED_MAX_TASKS];
static int s_task_count;

/* 任务表锁：网页处理器与云端同步任务会同时改这张表 */
static SemaphoreHandle_t s_lock;

/** 锁住任务表 */
static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

/** 释放任务表锁 */
static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

/* 每条任务上次触发的时刻（time_t 秒），用于防止同一秒重复触发 */
static time_t s_last_run[SCHED_MAX_TASKS];

/* SNTP 是否已经对上过时 */
static volatile bool s_time_synced;

static bool s_sntp_started;

/* 上次把时间存进 NVS 的时刻（微秒），用于控制存盘间隔 */
static int64_t s_last_time_save_us;

/* 时间快照存/取（定义在下面，SNTP 回调里要用） */
static void time_save_to_nvs(void);

/**
 * 把时区设成北京时间。
 *
 * 必须在起检查任务之前调用：断网重启时定时任务靠芯片 RTC 里的时间运行，
 * 那时 scheduler_time_start() 还没被调用过，不提前设就会按 UTC 触发（差 8 小时）。
 */
static void apply_timezone(void)
{
    /* 时区固定北京时间（UTC+8）：TZ 的格式是「_std offset」，CST-8 表示快 8 小时 */
    setenv("TZ", "CST-8", 1);
    tzset();
}

/**
 * 存进 NVS 的定时任务表
 */
static void store_save(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(SCHED_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 失败: %s", esp_err_to_name(err));
        return;
    }

    sched_store_t st = { .count = (uint8_t)s_task_count };
    memcpy(st.tasks, s_tasks, sizeof(s_tasks));
    err = nvs_set_blob(h, SCHED_NVS_KEY, &st, sizeof(st));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存定时任务失败: %s", esp_err_to_name(err));
    }
}

/**
 * 从 NVS 读回定时任务。
 *
 * @param out 读到的表
 * @return true 表示读到且内容合法
 */
static bool store_load(sched_store_t *out)
{
    nvs_handle_t h;
    if (nvs_open(SCHED_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }

    size_t len = sizeof(*out);
    esp_err_t err = nvs_get_blob(h, SCHED_NVS_KEY, out, &len);
    nvs_close(h);

    /* 长度必须完全一致：结构体改过之后旧固件写下的 blob 会短一截，
       多出来的字段是未初始化的内存，不能当任务读。 */
    if (err != ESP_OK || len != sizeof(*out)) {
        return false;
    }
    if (out->count > SCHED_MAX_TASKS) {
        return false;
    }

    /* 逐条校验字段，坏一条就整份作废（宁可没有定时，也不能乱动作） */
    for (int i = 0; i < out->count; i++) {
        const sched_task_t *t = &out->tasks[i];
        if (t->hour > 23 || t->minute > 59 || t->second > 59 ||
            t->days == 0 || (t->days & ~SCHED_DAILY) != 0) {
            ESP_LOGW(TAG, "NVS 里的定时任务不合法，忽略");
            return false;
        }
    }
    return true;
}

/**
 * SNTP 同步完成的回调。
 *
 * 对时成功后立刻存一次快照：之后哪怕按 EN 重启又没网，也能从这个准确时刻起步。
 *
 * @param tv 同步时刻
 */
static void on_time_sync(struct timeval *tv)
{
    s_time_synced = true;
    ESP_LOGI(TAG, "SNTP 对时完成");
    time_save_to_nvs();
    s_last_time_save_us = esp_timer_get_time();
    (void)tv;
}

/**
 * 判断时间是否可信。
 *
 * 系统时间 = 芯片 RTC 里的基准时刻 + RTC 计数器走过的秒数。RTC 域只在芯片电源级复位
 * （按 EN 键、重新上电）时归零，软件重启不动它。所以 SNTP 对过时之后只要不断电、
 * 不按 EN，时间一直可用；按 EN 重启后靠 time_load_from_nvs() 从 NVS 恢复。
 * 从没对过时、也没存过快照时时间是 1970 年，此时判为不可信。
 *
 * @return true 表示时间可用
 */
static bool time_is_valid(void)
{
    time_t now = time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm) == NULL) {
        return false;
    }
    return tm.tm_year > 100;   /* 1970 ~ 2069 年视为没对过时 */
}

/**
 * 把当前时间存进 NVS。
 *
 * 只在时间可信时才存：否则会把 1970 写进去，把上一次的好快照覆盖掉。
 */
static void time_save_to_nvs(void)
{
    if (!time_is_valid()) {
        return;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(TIME_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开时间 NVS 失败: %s", esp_err_to_name(err));
        return;
    }

    uint64_t epoch = (uint64_t)time(NULL);
    err = nvs_set_u64(h, TIME_NVS_KEY, epoch);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "存时间快照失败: %s", esp_err_to_name(err));
    }
}

/**
 * 从 NVS 读出上次存的时间快照，用它初始化系统时间。
 *
 * 芯片 RTC 在按 EN 重启时被清零，设备不知道自己停了多久，所以恢复出来的时间
 * 必然偏慢，误差 = 停机时长 + 上次存盘到停机的间隔。定时任务用这个时间照常执行。
 *
 * @return true 表示成功恢复出时间
 */
static bool time_load_from_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(TIME_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return false;   /* 第一次开机，还没有快照 */
    }

    uint64_t epoch = 0;
    err = nvs_get_u64(h, TIME_NVS_KEY, &epoch);
    nvs_close(h);
    if (err != ESP_OK || epoch == 0) {
        return false;
    }

    struct timeval tv = { .tv_sec = (time_t)epoch, .tv_usec = 0 };
    if (settimeofday(&tv, NULL) != 0) {
        ESP_LOGE(TAG, "用 NVS 快照设置系统时间失败");
        return false;
    }
    return time_is_valid();
}

/**
 * 检查所有定时任务，命中就执行。
 *
 * @param now 当前时刻
 */
static void check_tasks(time_t now)
{
    struct tm tm;
    if (localtime_r(&now, &tm) == NULL) {
        return;
    }

    /* 先在锁内挑出到点的任务，再在锁外执行：
       zone_ctrl_set_power() 会写 NVS，放在锁里会把网页处理器堵住。 */
    sched_task_t due[SCHED_MAX_TASKS];
    int idx[SCHED_MAX_TASKS];
    int n = 0;

    lock();

    /* tm_wday: 0=周日 … 6=周六，与 SCHED_DAY_* 的位序一致 */
    uint8_t today_bit = (uint8_t)(1u << tm.tm_wday);

    for (int i = 0; i < s_task_count; i++) {
        sched_task_t *t = &s_tasks[i];
        if (!t->enabled) {
            continue;
        }
        if ((t->days & today_bit) == 0) {
            continue;
        }
        if (t->hour != tm.tm_hour || t->minute != tm.tm_min || t->second != tm.tm_sec) {
            continue;
        }
        /* 同一秒里被检查到多次时只触发一次 */
        if (s_last_run[i] == now) {
            continue;
        }
        s_last_run[i] = now;
        due[n] = *t;
        idx[n] = i;
        n++;
    }

    unlock();

    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "定时任务 %d 触发：%02d:%02d:%02d → %s", idx[i],
                 due[i].hour, due[i].minute, due[i].second, due[i].on ? "开机" : "关机");
        zone_ctrl_set_power(due[i].on);
    }
}

/**
 * 定时检查任务：每秒检查一次，顺带每隔一段时间把时间存进 NVS。
 *
 * @param arg 未用
 */
static void sched_task(void *arg)
{
    (void)arg;
    while (1) {
        time_t now = time(NULL);
        if (time_is_valid()) {
            check_tasks(now);

            /* 定时存时间快照：按 EN 重启后靠它恢复时间。
               写 NVS 会阻塞几十毫秒，但不在任务表锁里，不影响网页与云端。 */
            if (esp_timer_get_time() - s_last_time_save_us >= (int64_t)TIME_SAVE_INTERVAL_MS * 1000) {
                s_last_time_save_us = esp_timer_get_time();
                time_save_to_nvs();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(SCHED_CHECK_INTERVAL_MS));
    }
}

esp_err_t scheduler_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            ESP_LOGE(TAG, "任务表锁创建失败");
            return ESP_ERR_NO_MEM;
        }
    }

    memset(s_tasks, 0, sizeof(s_tasks));
    memset(s_last_run, 0, sizeof(s_last_run));
    s_task_count = 0;
    s_time_synced = false;
    s_last_time_save_us = esp_timer_get_time();

    /* NVS 可能还没初始化过（scheduler 比 wifi_prov 晚，但顺序不保证）。
       必须先于时间快照的读取：快照就存在 NVS 里。 */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err != ESP_OK && nvs_err != ESP_ERR_NVS_NO_FREE_PAGES &&
        nvs_err != ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS 初始化失败: %s", esp_err_to_name(nvs_err));
    }

    /* 时区必须在起检查任务前设好，见 apply_timezone() 的说明 */
    apply_timezone();

    /* 芯片 RTC 在按 EN 重启时已被清零，这里先看能不能从 NVS 快照救回时间 */
    if (time_load_from_nvs()) {
        struct tm tm;
        time_t now = time(NULL);
        localtime_r(&now, &tm);
        ESP_LOGI(TAG, "已从 NVS 快照恢复时间：%04d-%02d-%02d %02d:%02d:%02d"
                      "（停机期间不计时，可能偏慢；联网后自动校正）",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                 tm.tm_hour, tm.tm_min, tm.tm_sec);
    } else if (time_is_valid()) {
        ESP_LOGI(TAG, "芯片 RTC 时间可用（软件重启，未按 EN）");
    } else {
        ESP_LOGI(TAG, "无有效时间（首次上电或按 EN 重启后无快照），联网对时前定时任务不执行");
    }

    sched_store_t st;
    if (store_load(&st)) {
        s_task_count = st.count;
        memcpy(s_tasks, st.tasks, sizeof(s_tasks));
        ESP_LOGI(TAG, "恢复定时任务 %d 条", s_task_count);
    } else {
        ESP_LOGI(TAG, "无定时任务记录");
    }

    BaseType_t ok = xTaskCreate(sched_task, "sched", 3072, NULL, 4, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "定时检查任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void scheduler_time_start(void)
{
    if (s_sntp_started) {
        return;
    }
    s_sntp_started = true;

    apply_timezone();

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        sizeof(s_sntp_servers) / sizeof(s_sntp_servers[0]),
        ESP_SNTP_SERVER_LIST(s_sntp_servers[0], s_sntp_servers[1]));
    cfg.wait_for_sync = false;      /* 不同步等待，联网后后台自动对时 */
    cfg.sync_cb = on_time_sync;
    cfg.start = true;

    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        s_sntp_started = false;
        ESP_LOGE(TAG, "SNTP 初始化失败: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "SNTP 对时已启动（北京时间）");
}

bool scheduler_time_valid(void)
{
    return time_is_valid();
}

bool scheduler_time_synced(void)
{
    return s_time_synced && time_is_valid();
}

void scheduler_get_time(int *year, int *mon, int *day,
                        int *hour, int *min, int *sec)
{
    if (year) *year = 0;
    if (mon)  *mon = 0;
    if (day)  *day = 0;
    if (hour) *hour = 0;
    if (min)  *min = 0;
    if (sec)  *sec = 0;

    if (!scheduler_time_valid()) {
        return;
    }
    time_t now = time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm) == NULL) {
        return;
    }
    if (year) *year = tm.tm_year + 1900;
    if (mon)  *mon = tm.tm_mon + 1;
    if (day)  *day = tm.tm_mday;
    if (hour) *hour = tm.tm_hour;
    if (min)  *min = tm.tm_min;
    if (sec)  *sec = tm.tm_sec;
}

int scheduler_get_tasks(sched_task_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }
    lock();
    int n = s_task_count;
    if (n > max) {
        n = max;
    }
    memcpy(out, s_tasks, (size_t)n * sizeof(sched_task_t));
    unlock();
    return n;
}

esp_err_t scheduler_add_task(const sched_task_t *task)
{
    if (task == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (task->hour > 23 || task->minute > 59 || task->second > 59) {
        return ESP_ERR_INVALID_ARG;
    }
    if (task->days == 0 || (task->days & ~SCHED_DAILY) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    lock();
    if (s_task_count >= SCHED_MAX_TASKS) {
        unlock();
        return ESP_ERR_NO_MEM;
    }

    s_tasks[s_task_count] = *task;
    s_last_run[s_task_count] = 0;
    s_task_count++;
    store_save();
    unlock();

    ESP_LOGI(TAG, "新增定时任务 %d：%02d:%02d:%02d → %s", s_task_count - 1,
             task->hour, task->minute, task->second, task->on ? "开机" : "关机");
    return ESP_OK;
}

esp_err_t scheduler_remove_task(int index)
{
    lock();
    if (index < 0 || index >= s_task_count) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }

    for (int i = index; i < s_task_count - 1; i++) {
        s_tasks[i] = s_tasks[i + 1];
        s_last_run[i] = s_last_run[i + 1];
    }
    s_task_count--;
    memset(&s_tasks[s_task_count], 0, sizeof(s_tasks[s_task_count]));
    s_last_run[s_task_count] = 0;
    store_save();
    unlock();

    ESP_LOGI(TAG, "删除定时任务 %d，剩余 %d 条", index, s_task_count);
    return ESP_OK;
}

esp_err_t scheduler_set_enabled(int index, bool enabled)
{
    lock();
    if (index < 0 || index >= s_task_count) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    s_tasks[index].enabled = enabled;
    store_save();
    unlock();
    return ESP_OK;
}

esp_err_t scheduler_update_task(int index, const sched_task_t *task)
{
    if (task == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (task->hour > 23 || task->minute > 59 || task->second > 59) {
        return ESP_ERR_INVALID_ARG;
    }
    if (task->days == 0 || (task->days & ~SCHED_DAILY) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    lock();
    if (index < 0 || index >= s_task_count) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    s_tasks[index] = *task;
    store_save();
    unlock();
    return ESP_OK;
}

/**
 * 整体替换定时表。
 *
 * 云端下发的是一整张表，不是逐条增量，所以需要一次性覆盖。
 * 先整体校验，有一条不合法就整批拒绝 —— 宁可让云端那边显示「设置失败」重发，
 * 也不能让一半生效一半不生效。
 */
esp_err_t scheduler_replace_all(const sched_task_t *tasks, int count)
{
    if (tasks == NULL && count > 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (count < 0 || count > SCHED_MAX_TASKS) {
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < count; i++) {
        if (tasks[i].hour > 23 || tasks[i].minute > 59 || tasks[i].second > 59) {
            return ESP_ERR_INVALID_ARG;
        }
        if (tasks[i].days == 0 || (tasks[i].days & ~SCHED_DAILY) != 0) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    lock();
    s_task_count = count;
    for (int i = 0; i < count; i++) {
        s_tasks[i] = tasks[i];
    }
    store_save();
    unlock();

    ESP_LOGI(TAG, "定时表已整体替换，共 %d 条", count);
    return ESP_OK;
}
