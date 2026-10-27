/*
 * relay —— 加热继电器 GPIO 输出
 *
 * 只负责「输出电平」，不含任何温控逻辑（那是 zone_ctrl 的事）。
 * 引脚列表与有效电平由 Kconfig 配置（CONFIG_MZT_RELAY_GPIOS / _ACTIVE_LOW）。
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 加热路数 */
#define RELAY_COUNT 6

/**
 * 初始化继电器引脚，全部置为「断开」状态（安全默认：不加热）。
 * @return ESP_OK 成功
 */
esp_err_t relay_init(void);

/**
 * 开关某一路继电器。
 * @param idx  继电器序号（0 ~ RELAY_COUNT-1）
 * @param on   true 吸合（加热），false 断开
 */
void relay_set(int idx, bool on);

/** 读取某一路继电器的实际输出状态 */
bool relay_get(int idx);

#ifdef __cplusplus
}
#endif
