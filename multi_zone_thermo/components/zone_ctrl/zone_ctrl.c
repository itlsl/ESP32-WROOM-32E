/*
 * zone_ctrl —— 多路温控状态机实现
 *
 * 全机共用一个目标温度：实测低于目标就吸合继电器，达到或高于目标就断开。
 * 模式来自巴法云 010 温控器主题，设备只能加热，因此只有「自动」和「制热」
 * 允许加热，其余模式一律停止全部加热。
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
static float s_target = DEFAULT_TARGET_C;
static int s_mode = ZONE_MODE_AUTO;
static bool s_power;

/** 只有自动和制热允许加热，其余模式（制冷/节能/通风）停止全部加热 */
static bool mode_allows_heat(int mode)
{
    return mode == ZONE_MODE_AUTO || mode == ZONE_MODE_HEAT;
}

/**
 * 初始化温控状态机与继电器。
 *
 * 上电即「开机」：温控逻辑立刻生效，低于目标温度的通道会吸合继电器；
 * 只有巴法云下发 off 时才由 on_bemfa_command() 关掉。
 *
 * @return ESP_OK 成功
 */
esp_err_t zone_ctrl_init(void)
{
    memset(s_zone, 0, sizeof(s_zone));
    s_target = DEFAULT_TARGET_C;
    s_mode = ZONE_MODE_AUTO;
    /* 上电即开机：温控逻辑直接生效，低于目标温度的通道会吸合继电器。
       巴法云下发 off 时才由 on_bemfa_command() 关掉。 */
    s_power = true;

    ESP_ERROR_CHECK(relay_init());
    ESP_LOGI(TAG, "温控就绪：%d 路，低于目标温度即加热", ZONE_CTRL_COUNT);
    return ESP_OK;
}

/**
 * 灌入各路实测温度并执行加热判定，直接驱动继电器。
 *
 * 判据是「当前温度 < 目标温度 → 加热，≥ 目标温度 → 停止」，没有回差。
 *
 * @param temps 实测温度数组
 * @param n     有效路数（不足 ZONE_CTRL_COUNT 时其余路沿用上次的温度）
 */
void zone_ctrl_update(const float *temps, int n)
{
    bool allow = s_power && mode_allows_heat(s_mode);

    int m = (n < ZONE_CTRL_COUNT) ? n : ZONE_CTRL_COUNT;
    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        if (i < m) {
            s_zone[i].current = temps[i];
        }

        if (!allow) {
            s_zone[i].heating = false;
        } else if (s_zone[i].current < s_target) {
            /* 低于目标温度就加热 */
            s_zone[i].heating = true;
        } else {
            /* 等于或高于目标温度一律不加热 */
            s_zone[i].heating = false;
        }

        if (s_zone[i].heating != relay_get(i)) {
            ESP_LOGI(TAG, "通道 %d 继电器 %s（实测 %.1f℃，目标 %.1f℃）",
                     i + 1, s_zone[i].heating ? "吸合加热" : "断开",
                     s_zone[i].current, s_target);
        }
        relay_set(i, s_zone[i].heating);
    }
}

/**
 * 设置整机目标温度。
 *
 * 只取整数：网页与巴法云 APP 两条设置路径必须得到同一个值。
 *
 * @param target 目标温度（℃）
 */
void zone_ctrl_set_target(float target)
{
    /* 预设温度只取整数，APP 与网页两条设置路径一致 */
    s_target = lroundf(target);
}

/**
 * 取整机目标温度。
 *
 * @return 目标温度（℃）
 */
float zone_ctrl_get_target(void)
{
    return s_target;
}

/**
 * 设置运行模式。
 *
 * @param mode 巴法云模式码（0 自动 / 2 制冷 / 3 制热 / 4 通风 / 5 节能）
 */
void zone_ctrl_set_mode(int mode)
{
    s_mode = mode;
}

/**
 * 取当前模式。
 *
 * @return 巴法云模式码
 */
int zone_ctrl_get_mode(void)
{
    return s_mode;
}

/**
 * 开关整机温控。
 *
 * 关闭时立即断开全部继电器；重新打开后由下一次温控判定决定是否加热。
 *
 * @param on true 开机，false 关机
 */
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

/**
 * 取整机开关状态。
 *
 * @return true 已开机
 */
bool zone_ctrl_get_power(void)
{
    return s_power;
}

/**
 * 取某一路的温控状态。
 *
 * @param zone 通道序号（0 ~ ZONE_CTRL_COUNT-1）
 * @return 该路状态；序号越界返回 NULL
 */
const zone_ctrl_state_t *zone_ctrl_get(int zone)
{
    if (zone < 0 || zone >= ZONE_CTRL_COUNT) {
        return NULL;
    }
    return &s_zone[zone];
}
