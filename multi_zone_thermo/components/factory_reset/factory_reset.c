/*
 * factory_reset —— 长按 BOOT 键恢复出厂的实现
 *
 * 三个坑，都在代码里踩过才知道，改动时别踩回去：
 *
 *   1. 检测必须放在系统启动之后。「上电时按住 BOOT」是下载模式，
 *      芯片复位时采样到 GPIO0 为低就不跑应用，程序根本没机会执行。
 *      所以是「开机后按住 8 秒」，不是「上电时按住」。
 *
 *   2. 确认之后不能立刻重启。GPIO0 是 strapping 引脚，复位瞬间为低会进下载模式，
 *      esp_restart() 也是一次复位 —— 按着 BOOT 重启，设备就再也起不来了。
 *      必须等 BOOT 松开再复位。
 *
 *   3. 清 WiFi 凭据不能只擦自己那份。esp_wifi 自己也在 flash 里存了一份 STA 配置，
 *      不一起清掉的话，下次启动 wifi_prov_start() 会把它当成「官方 BLE 配网存的」
 *      收编回来，设备照样连上旧网络，等于没清。
 */

#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "factory_reset.h"
#include "wifi_prov.h"

#define TAG "factory_reset"

/* BOOT 键在经典 ESP32 上是 GPIO0：按下接地，内部上拉时读到 1 */
#define BOOT_GPIO         GPIO_NUM_0
/* 采样周期，100ms 足够分辨「按住」和「点一下」 */
#define POLL_MS           100
/* BOOT 松开后再等这么久才复位，给引脚一点稳定时间 */
#define RESTART_DELAY_MS  1000

/** 要清掉的「用户设置」。
 *
 *  命名空间与键名必须与各组件保持一致，这里集中列出来，
 *  恢复出厂到底动了什么一眼能看全。
 *
 *  mzt_auth（管理口令）不在表里：那个命名空间归 web_auth 管，
 *  由调用方先调 web_auth_reset_to_default()，免得重启前还用着旧口令。
 *  mzt_aliyun（设备三元组）有意保留：它是设备身份，不是用户设置。
 *  mzt_dev（设备编号）同样保留，理由一样 —— 恢复出厂后热点名与屏幕编号不能变。 */
typedef struct {
    const char *ns;
    const char *key;
} nvs_key_t;

static const nvs_key_t s_erase_keys[] = {
    { "mzt_ctrl",  "state" },   /* 目标温度、上限、模式、整机开关 */
    { "mzt_ctrl",  "zones" },   /* 启用的温室掩码 */
    { "mzt_ctrl",  "hyst"  },   /* 各模式回差 */
    { "mzt_sched", "tasks" },   /* 定时任务表 */
    { "mzt_cloud", "gate"  },   /* 云端门禁开关：恢复出厂后回到「未启用」 */
};

/* 这几个变量跨任务读写：BOOT 监测任务写，httpd 任务读。
   都要 volatile —— 否则编译器可以把它们缓存进寄存器，跨任务的改动就看不见了。 */

/** 长按已触发，等待网页确认 */
static volatile bool     s_pending;
/** 确认有效期截止时刻（esp_timer 微秒） */
static volatile int64_t  s_pending_until_us;
/** 已安排重启，等 BOOT 松开 */
static volatile bool     s_restart_wait_release;
/** 允许重启的时刻（esp_timer 微秒） */
static volatile int64_t  s_restart_at_us;

/* ------------------------------------------------------------------ */
/* 内部工具                                                            */
/* ------------------------------------------------------------------ */

/**
 * 擦掉 NVS 里的一个键。
 *
 * 键不存在不算错 —— 本来就是默认值的状态。
 */
static void erase_key(const char *ns, const char *key)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "打开 NVS %s 失败: %s", ns, esp_err_to_name(err));
        return;
    }

    err = nvs_erase_key(h, key);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "擦除 %s/%s 失败: %s", ns, key, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "已擦除 %s/%s", ns, key);
    }
    nvs_commit(h);
    nvs_close(h);
}

/** 记下「有人长按了 BOOT」，等网页端确认。 */
static void trigger(void)
{
    s_pending = true;
    s_pending_until_us = esp_timer_get_time() + (int64_t)FACTORY_RESET_CONFIRM_MS * 1000;
    ESP_LOGW(TAG, "检测到 BOOT 键长按 %d 秒，等待网页端确认",
             FACTORY_RESET_HOLD_MS / 1000);
}

/* ------------------------------------------------------------------ */
/* BOOT 键监测任务                                                      */
/* ------------------------------------------------------------------ */

/**
 * 一直盯着 BOOT 键。
 *
 * 按住到超过门限就置一次触发标志；松开后重新计数。
 * 同时负责执行「等 BOOT 松开再复位」这件事。
 */
static void boot_task(void *arg)
{
    int64_t press_at = 0;      /* 本次按住的起始时刻，0 表示没按 */
    bool    reported = false;   /* 本次按住已经报过，避免一直重复触发 */

    for (;;) {
        int     level = gpio_get_level(BOOT_GPIO);
        int64_t now   = esp_timer_get_time();

        if (level == 0) {
            if (press_at == 0) {
                press_at = now;
            } else if (!reported &&
                       (now - press_at) >= (int64_t)FACTORY_RESET_HOLD_MS * 1000) {
                reported = true;
                trigger();
            }
        } else {
            press_at = 0;
            reported = false;
        }

        /* 复位必须发生在 BOOT 松开之后：GPIO0 是 strapping 引脚，
           复位瞬间为低会进下载模式，设备就再也起不来了。

           两段等待：先等松开，再等 RESTART_DELAY_MS 确认它一直松着。
           中间如果又被按下，就把复位取消掉重新等 —— 按着 BOOT 复位会变砖。 */
        if (s_restart_wait_release && level == 1) {
            s_restart_wait_release = false;
            s_restart_at_us = now + (int64_t)RESTART_DELAY_MS * 1000;
            ESP_LOGW(TAG, "BOOT 已松开，稍后重启");
        }
        if (s_restart_at_us) {
            if (level != 1) {
                ESP_LOGW(TAG, "BOOT 又被按下了，暂缓重启");
                s_restart_at_us = 0;
                s_restart_wait_release = true;
            } else if (now >= s_restart_at_us) {
                ESP_LOGW(TAG, "恢复出厂完成，正在重启");
                esp_restart();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

esp_err_t factory_reset_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOOT_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };

    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "配置 BOOT 引脚失败: %s", esp_err_to_name(err));
        return err;
    }

    if (xTaskCreate(boot_task, "boot_key", 3072, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "BOOT 监测任务创建失败");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "BOOT 键监测已启动，开机后长按 %d 秒可触发恢复出厂",
             FACTORY_RESET_HOLD_MS / 1000);
    return ESP_OK;
}

bool factory_reset_pending(void)
{
    if (!s_pending) {
        return false;
    }
    if (esp_timer_get_time() >= s_pending_until_us) {
        s_pending = false;
        ESP_LOGI(TAG, "等待确认已超时，本次触发作废");
        return false;
    }
    return true;
}

void factory_reset_clear_pending(void)
{
    s_pending = false;
}

esp_err_t factory_reset_apply(void)
{
    if (!factory_reset_pending()) {
        return ESP_ERR_INVALID_STATE;
    }

    for (size_t i = 0; i < sizeof(s_erase_keys) / sizeof(s_erase_keys[0]); i++) {
        erase_key(s_erase_keys[i].ns, s_erase_keys[i].key);
    }

    /* WiFi 凭据：连 esp_wifi 自己那份 STA 配置一起清，
       否则下次启动会被当成「官方 BLE 配网存的」收编回来。 */
    wifi_prov_clear_credentials();

    s_pending = false;
    s_restart_wait_release = true;

    ESP_LOGW(TAG, "恢复出厂设置已执行，等待 BOOT 松开后重启");
    return ESP_OK;
}
