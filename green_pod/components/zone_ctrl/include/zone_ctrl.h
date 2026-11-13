/*
 * zone_ctrl —— 多路温控状态机
 *
 * 每路 = 一个 NTC 温度采集 + 一个加热继电器。整机共用一个目标温度。
 *
 * 加热判据带回差：低于「目标温度 - 模式回差」才开始加热，加热到目标温度才停止，
 * 两者之间保持上一次的状态。回差由用户设置，默认自动 1℃ / 制热 0.5℃ / 节能 2℃。
 *
 * 模式来自阿里云物模型的 mode 属性：
 *   0 自动 / 2 制冷 / 3 制热 / 4 通风 / 5 节能
 * 本设备只能加热，因此只有「自动」「制热」「节能」允许加热，其余模式一律停止全部加热。
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 加热路数 */
#define ZONE_CTRL_COUNT 6

/** 六路全启用时的掩码（bit0 = 通道 1） */
#define ZONE_ALL_MASK  ((1u << ZONE_CTRL_COUNT) - 1)

/** 小于等于此温度视为读数无效（不可能出现的低温）：无效时该路不加热，屏幕显示为 "--" */
#define ZONE_TEMP_INVALID  (-50.0f)

/** 模式码（与物模型 mode 属性一致） */
#define ZONE_MODE_AUTO   0
#define ZONE_MODE_COLD   2
#define ZONE_MODE_HEAT   3
#define ZONE_MODE_FAN    4
#define ZONE_MODE_ECO    5

/** 目标温度上限（设置页可调）的合法区间与默认值 */
#define ZONE_MAX_TARGET_MIN_C      (0.0f)
#define ZONE_MAX_TARGET_MAX_C      (100.0f)
#define ZONE_MAX_TARGET_DEFAULT_C  (40.0f)

/** 单路温控状态 */
typedef struct {
    float current;   /**< 实测温度（℃） */
    bool heating;    /**< 继电器是否吸合（正在加热） */
} zone_ctrl_state_t;

/**
 * 单路的手动接管状态（调试用）。
 *
 * 手动接管是「直接操作继电器」：不受温度判定、模式限制、整机总开关的约束，
 * 调试时需要能单独点开任意一路，不受其它条件干扰。
 */
typedef enum {
    ZONE_MANUAL_AUTO = 0,  /**< 跟随温控逻辑（默认） */
    ZONE_MANUAL_ON,        /**< 强制吸合加热 */
    ZONE_MANUAL_OFF,       /**< 强制断开 */
} zone_manual_t;

/**
 * 初始化：继电器全部置为断开，并从 NVS 恢复上次的目标温度/模式/总开关。
 *
 * 没有历史记录时用默认值：25℃、自动、开机。
 */
esp_err_t zone_ctrl_init(void);

/**
 * 灌入各路实测温度并执行加热判定（决定各路继电器开合）。
 * @param temps 实测温度数组
 * @param n     有效路数
 */
void zone_ctrl_update(const float *temps, int n);

/**
 * 设置整机目标温度（网页与云端 App 共用），只取整数；设置后立刻存入 NVS。
 *
 * 超过上限时自动截到上限 —— 网页与 APP 都从这一个口进，上限因此对两边都生效。
 */
void zone_ctrl_set_target(float target);

/** 取整机目标温度 */
float zone_ctrl_get_target(void);

/**
 * 设置目标温度上限（设置页可调），只取整数；设置后立刻存入 NVS。
 *
 * 上限本身限制在 ZONE_MAX_TARGET_MIN_C ~ ZONE_MAX_TARGET_MAX_C；
 * 调低到当前目标温度以下时，目标温度会被一起拉下来。
 */
void zone_ctrl_set_max_target(float max);

/** 取目标温度上限 */
float zone_ctrl_get_max_target(void);

/** 设置模式（云端 App 下发用）；设置后立刻存入 NVS */
void zone_ctrl_set_mode(int mode);

/** 取当前模式 */
int zone_ctrl_get_mode(void);

/** 回差（℃）的合法区间 */
#define ZONE_HYST_MIN_C  (0.0f)
#define ZONE_HYST_MAX_C  (10.0f)

/** 各模式回差的默认值 */
#define ZONE_HYST_DEFAULT_AUTO_C  (1.0f)
#define ZONE_HYST_DEFAULT_HEAT_C  (0.5f)
#define ZONE_HYST_DEFAULT_ECO_C   (2.0f)

/**
 * 设置某个模式的回差（起始加热阈值相对目标温度的落后量）。
 *
 * 精度 0.1℃，超出 0 ~ 10℃ 会被截到区间内；设置后立刻存入 NVS。
 * 只接受 0 自动 / 3 制热 / 5 节能，其余模式忽略。
 *
 * @param mode 模式码
 * @param hyst 回差（℃）
 */
void zone_ctrl_set_hysteresis(int mode, float hyst);

/**
 * 取某个模式的回差。
 *
 * @param mode 模式码（0 自动 / 3 制热 / 5 节能）
 * @return 回差（℃）；制冷 / 通风模式返回 0
 */
float zone_ctrl_get_hysteresis(int mode);

/** 设置总开关（云端 App 下发用）；设置后立刻存入 NVS */
void zone_ctrl_set_power(bool on);

/** 取总开关状态 */
bool zone_ctrl_get_power(void);

/** 取某一路的状态 */
const zone_ctrl_state_t *zone_ctrl_get(int zone);

/**
 * 设置启用哪些温室（网页「启用的温室」页面用），设置后立刻存入 NVS。
 *
 * 未启用的路完全不参与温控：继电器强制断开，手动接管被解除 ——
 * 也就是整机上「这块加热器不存在」。温度照常采样（调试页仍能看到读数），
 * 但不上报云端、不进屏幕轮播、不在主面板显示。
 *
 * @param mask bit0~bit5 对应通道 1~6，1 = 启用；超出 ZONE_ALL_MASK 的位被忽略
 */
void zone_ctrl_set_enabled_mask(uint32_t mask);

/**
 * 取启用掩码。
 *
 * @return bit0~bit5 对应通道 1~6，1 = 启用
 */
uint32_t zone_ctrl_get_enabled_mask(void);

/**
 * 某一路是否启用。
 *
 * @param zone 通道序号（0 ~ ZONE_CTRL_COUNT-1）
 * @return true 表示启用；序号越界返回 false
 */
bool zone_ctrl_is_enabled(int zone);

/**
 * 设置某一路的手动接管状态（调试用）。
 *
 * 设置后立即生效（不等下一次温控判定）。
 *
 * @param zone 通道序号（0 ~ ZONE_CTRL_COUNT-1）
 * @param mode 接管状态
 */
void zone_ctrl_set_manual(int zone, zone_manual_t mode);

/**
 * 取某一路的手动接管状态。
 *
 * @param zone 通道序号（0 ~ ZONE_CTRL_COUNT-1）
 * @return 接管状态；序号越界返回 ZONE_MANUAL_AUTO
 */
zone_manual_t zone_ctrl_get_manual(int zone);

#ifdef __cplusplus
}
#endif
