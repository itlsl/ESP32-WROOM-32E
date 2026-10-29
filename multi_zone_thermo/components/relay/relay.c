/*
 * relay —— 加热继电器 GPIO 输出实现
 *
 * 只做「输出电平」这一件事，任何温控判断都在 zone_ctrl 里。
 * 引脚列表与有效电平由 Kconfig 给定（CONFIG_MZT_RELAY_GPIOS /
 * CONFIG_MZT_RELAY_ACTIVE_LOW），引脚顺序与温度通道一一对应。
 */

#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "driver/gpio.h"
#include "sdkconfig.h"

#include "relay.h"

#define TAG "relay"

/* Kconfig 的 bool 关闭时宏是「未定义」而不是 0，不能直接用 #if 判断 */
#ifdef CONFIG_MZT_RELAY_ACTIVE_LOW
#define RELAY_ACTIVE_LOW 1
#else
#define RELAY_ACTIVE_LOW 0
#endif

static int s_gpio[RELAY_COUNT];
static bool s_state[RELAY_COUNT];
static bool s_ready;

/**
 * 把 "13,14,27" 这类逗号分隔的配置串解析成 GPIO 数组。
 *
 * 解析不满 RELAY_COUNT 个时，剩下的引脚保持 -1（初始化时会报错）。
 *
 * @param spec 逗号分隔的 GPIO 编号串
 */
static void parse_gpios(const char *spec)
{
    for (int i = 0; i < RELAY_COUNT; i++) {
        s_gpio[i] = -1;
    }

    const char *p = spec;
    for (int i = 0; i < RELAY_COUNT && p && *p; i++) {
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p) {
            break;
        }
        s_gpio[i] = (int)v;
        p = (*end == ',') ? end + 1 : end;
    }
}

/**
 * 把继电器引脚配成输出并全部置为「断开」。
 *
 * 上电默认不加热是安全要求：加热模块还没接负载时也不会误动作。
 *
 * @return ESP_OK 成功；引脚未配齐或 GPIO 配置失败时返回错误
 */
esp_err_t relay_init(void)
{
    parse_gpios(CONFIG_MZT_RELAY_GPIOS);

    gpio_config_t io_conf = {
        .pin_bit_mask = 0,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    for (int i = 0; i < RELAY_COUNT; i++) {
        if (s_gpio[i] < 0) {
            ESP_LOGE(TAG, "继电器 %d 的 GPIO 未配置", i + 1);
            return ESP_ERR_INVALID_ARG;
        }
        io_conf.pin_bit_mask = 1ULL << s_gpio[i];
        esp_err_t err = gpio_config(&io_conf);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "GPIO%d 配置失败: %s", s_gpio[i], esp_err_to_name(err));
            return err;
        }
        s_state[i] = false;
        relay_set(i, false);
    }

    s_ready = true;
    ESP_LOGI(TAG, "继电器就绪：GPIO %d,%d,%d,%d,%d,%d（%s触发）",
             s_gpio[0], s_gpio[1], s_gpio[2], s_gpio[3], s_gpio[4], s_gpio[5],
             RELAY_ACTIVE_LOW ? "低电平" : "高电平");
    return ESP_OK;
}

/**
 * 驱动某一路继电器。
 *
 * 有效电平随模块而变：低电平触发模块吸合时输出 0，高电平触发模块吸合时输出 1。
 *
 * @param idx 继电器序号（0 ~ RELAY_COUNT-1）
 * @param on  true 吸合加热，false 断开
 */
void relay_set(int idx, bool on)
{
    if (idx < 0 || idx >= RELAY_COUNT || !s_ready) {
        return;
    }
#if RELAY_ACTIVE_LOW
    gpio_set_level(s_gpio[idx], on ? 0 : 1);
#else
    gpio_set_level(s_gpio[idx], on ? 1 : 0);
#endif
    s_state[idx] = on;
}

/**
 * 读某一路继电器当前的状态。
 *
 * @param idx 继电器序号（0 ~ RELAY_COUNT-1）
 * @return true 表示已吸合加热；序号越界时返回 false
 */
bool relay_get(int idx)
{
    if (idx < 0 || idx >= RELAY_COUNT) {
        return false;
    }
    return s_state[idx];
}
