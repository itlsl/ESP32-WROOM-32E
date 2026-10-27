/*
 * temp_sensors —— 多路 NTC 温度采集
 *
 * 传感器：NTC B395010K（R25 = 10kΩ，B = 3950K）
 * 通道：6 路 ADC1 单端采样，GPIO 34 / 35 / 32 / 33 / 36 / 39
 *       （全在 ADC1，与 WiFi 共存不冲突；ADC2 在 WiFi 开启时不可用）
 *
 * 分压拓扑（**待原理图确认**）：
 *   3V3 ── Rp(10k) ── ADC ── NTC ── GND
 *   ADC 端电压 V = VCC * R_ntc / (Rp + R_ntc)
 *
 * 目前开发板上还没画这个电路，采样点是浮空的，因此默认走模拟模式
 * （见 temp_sensors.c 里的 TEMP_SENSOR_SIMULATE）。电路画好后把它改成 0
 * 即可切回真实采样，只需要核对 Rp 的实际阻值和 NTC 的 B 值。
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 温度通道数 */
#define TEMP_SENSOR_COUNT 6

/**
 * 初始化 ADC1 单元、通道与校准句柄。
 * @return ESP_OK 成功
 */
esp_err_t temp_sensors_init(void);

/**
 * 读取各通道温度（℃），顺序与 GPIO 顺序一致：
 * GPIO34 / 35 / 32 / 33 / 36 / 39。
 * @param out  输出数组
 * @param max  out 的容量（路数）
 * @return 实际写入 out 的路数
 */
int temp_sensors_read(float *out, int max);

#ifdef __cplusplus
}
#endif
