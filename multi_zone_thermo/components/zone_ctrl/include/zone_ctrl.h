/*
 * zone_ctrl —— 多路温控状态机
 *
 * 每路 = 一个 NTC 温度采集 + 一个加热继电器。温度低于目标温度（带回差）就吸合继电器加热，
 * 高于目标温度就断开。
 *
 * 模式来自巴法云 010 温控器主题：
 *   0 自动 / 2 制冷 / 3 制热 / 4 通风 / 5 节能
 * 本设备只能加热，因此只有「自动」和「制热」允许加热，其余模式一律停止全部加热。
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 加热路数 */
#define ZONE_CTRL_COUNT 6

/** 巴法云 010 的模式码 */
#define ZONE_MODE_AUTO   0
#define ZONE_MODE_COLD   2
#define ZONE_MODE_HEAT   3
#define ZONE_MODE_FAN    4
#define ZONE_MODE_ECO    5

/** 单路温控状态 */
typedef struct {
    float target;    /**< 目标温度（℃） */
    float current;   /**< 实测温度（℃） */
    bool heating;    /**< 继电器是否吸合（正在加热） */
} zone_ctrl_state_t;

/**
 * 初始化：继电器全部置为断开。
 */
esp_err_t zone_ctrl_init(void);

/**
 * 灌入各路实测温度并执行滞回判定（决定各路继电器开合）。
 * @param temps 实测温度数组
 * @param n     有效路数
 */
void zone_ctrl_update(const float *temps, int n);

/** 设置某一路的目标温度（网页设置用） */
void zone_ctrl_set_zone_target(int zone, float target);

/** 设置全部路的目标温度（巴法云 APP 整机设定用） */
void zone_ctrl_set_all_targets(float target);

/** 取某一路的目标温度 */
float zone_ctrl_get_zone_target(int zone);

/** 设置模式（巴法云 APP 下发用） */
void zone_ctrl_set_mode(int mode);

/** 取当前模式 */
int zone_ctrl_get_mode(void);

/** 设置总开关（巴法云 APP 下发用） */
void zone_ctrl_set_power(bool on);

/** 取总开关状态 */
bool zone_ctrl_get_power(void);

/** 取某一路的状态 */
const zone_ctrl_state_t *zone_ctrl_get(int zone);

#ifdef __cplusplus
}
#endif
