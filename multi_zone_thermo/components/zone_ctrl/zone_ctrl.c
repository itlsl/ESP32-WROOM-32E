/*
 * zone_ctrl —— 多路温控状态机实现
 */

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "sdkconfig.h"

#include "relay.h"
#include "zone_ctrl.h"

#define TAG "zone_ctrl"

/* 目标温度初值：APP 还没下发前的安全值 */
#define DEFAULT_TARGET_C  25.0f

static zone_ctrl_state_t s_zone[ZONE_CTRL_COUNT];
static int s_mode = ZONE_MODE_AUTO;
static bool s_power;

/** 只有自动和制热允许加热，其余模式（制冷/节能/通风）停止全部加热 */
static bool mode_allows_heat(int mode)
{
    return mode == ZONE_MODE_AUTO || mode == ZONE_MODE_HEAT;
}

esp_err_t zone_ctrl_init(void)
{
    memset(s_zone, 0, sizeof(s_zone));
    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        s_zone[i].target = DEFAULT_TARGET_C;
    }
    s_mode = ZONE_MODE_AUTO;
    s_power = false;

    ESP_ERROR_CHECK(relay_init());
    ESP_LOGI(TAG, "温控就绪：%d 路，回差 %.1f℃", ZONE_CTRL_COUNT, CONFIG_MZT_HYSTERESIS_C);
    return ESP_OK;
}

void zone_ctrl_update(const float *temps, int n)
{
    const float hys = CONFIG_MZT_HYSTERESIS_C;
    bool allow = s_power && mode_allows_heat(s_mode);

    int m = (n < ZONE_CTRL_COUNT) ? n : ZONE_CTRL_COUNT;
    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        if (i < m) {
            s_zone[i].current = temps[i];
        }

        if (!allow) {
            s_zone[i].heating = false;
        } else if (s_zone[i].current < s_zone[i].target - hys) {
            s_zone[i].heating = true;
        } else if (s_zone[i].current > s_zone[i].target + hys) {
            s_zone[i].heating = false;
        }
        /* 落在回差区间内时保持原状，避免临界抖动 */

        if (s_zone[i].heating != relay_get(i)) {
            ESP_LOGI(TAG, "通道 %d 继电器 %s（实测 %.1f℃，目标 %.1f℃）",
                     i + 1, s_zone[i].heating ? "吸合加热" : "断开",
                     s_zone[i].current, s_zone[i].target);
        }
        relay_set(i, s_zone[i].heating);
    }
}

void zone_ctrl_set_zone_target(int zone, float target)
{
    if (zone >= 0 && zone < ZONE_CTRL_COUNT) {
        /* 预设温度只取整数，APP 与网页两条设置路径一致 */
        s_zone[zone].target = lroundf(target);
    }
}

void zone_ctrl_set_all_targets(float target)
{
    float t = lroundf(target);
    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        s_zone[i].target = t;
    }
}

float zone_ctrl_get_zone_target(int zone)
{
    if (zone >= 0 && zone < ZONE_CTRL_COUNT) {
        return s_zone[zone].target;
    }
    return 0.0f;
}

void zone_ctrl_set_mode(int mode)
{
    s_mode = mode;
}

int zone_ctrl_get_mode(void)
{
    return s_mode;
}

void zone_ctrl_set_power(bool on)
{
    s_power = on;
    if (!on) {
        for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
            s_zone[i].heating = false;
            relay_set(i, false);
        }
    }
}

bool zone_ctrl_get_power(void)
{
    return s_power;
}

const zone_ctrl_state_t *zone_ctrl_get(int zone)
{
    if (zone < 0 || zone >= ZONE_CTRL_COUNT) {
        return NULL;
    }
    return &s_zone[zone];
}
