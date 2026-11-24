/*
 * temp_sensors —— 多路 NTC 温度采集
 *
 * 传感器：NTC B395010K（R25 = 10kΩ，B = 3950K）
 * 通道：6 路 ADC1 单端采样，GPIO 34 / 35 / 32 / 33 / 36 / 39
 *       （全在 ADC1，与 WiFi 共存不冲突；ADC2 在 WiFi 开启时不可用）
 *
 * 分压拓扑：
 *   3V3 ── Rp(10k) ── ADC ── NTC ── GND
 *   ADC 端电压 V = VCC * R_ntc / (Rp + R_ntc)
 *
 * 6 路实物传感器已全部接好，默认全部走真实采样。
 * 走真实采样的通道由 temp_sensors.c 里的 `SENSOR_REAL_MASK` 逐位开启，
 * 没开启的通道返回模拟值，用于传感器临时断开时兜底。
 *
 * 去抖：采样在组件内部的任务里按固定周期跑，每路先取 8 个样本的中位数、
 * 再过一阶低通（时间常数约 6.7 秒），对外只提供滤波后的结果。
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 温度通道数 */
#define TEMP_SENSOR_COUNT 6

/** 无效读数：采样失败或换算越界（不可能出现的低温） */
#define TEMP_SENSOR_INVALID  (-99.0f)

/** 合理温度区间（℃）：超出视为读数错误（引脚悬空、开路、短路等）。
    下限收到 -10℃：NTC 开路时算出来是 -32℃ 这种假低温，必须挡住。 */
#define TEMP_SENSOR_MIN_VALID_C  (-10.0f)
#define TEMP_SENSOR_MAX_VALID_C  (100.0f)

/**
 * 初始化 ADC1 单元、通道与校准句柄。
 * @return ESP_OK 成功
 */
esp_err_t temp_sensors_init(void);

/**
 * 读取各通道温度（℃），顺序与 GPIO 顺序一致：
 * GPIO34 / 35 / 32 / 33 / 36 / 39。
 *
 * 读的是采样任务最近一轮算好的滤波结果（中位数 + 低通），
 * 不阻塞、也不触发采样。某路当前无效时该位填 TEMP_SENSOR_INVALID。
 *
 * @param out  输出数组
 * @param max  out 的容量（路数）
 * @return 实际写入 out 的路数
 */
int temp_sensors_read(float *out, int max);

#ifdef __cplusplus
}
#endif
