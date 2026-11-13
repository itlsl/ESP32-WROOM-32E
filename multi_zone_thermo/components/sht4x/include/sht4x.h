/*
 * sht4x —— SHT4x 系列温湿度传感器（SHT40 / SHT41 / SHT45）
 *
 * 挂在 I2C 控制器 1 上（SDA = GPIO4，SCL = GPIO5），与 OLED 的 I2C0 互不干扰。
 * 组件内部自带周期采样任务，对外只提供「读最近一次缓存值」的接口，
 * 上层（web_server）不需要、也不应该直接驱动 I2C。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 初始化 SHT4x 组件：建立 I2C 总线、挂载器件、拉起采样任务。
 *
 * 不阻塞（软复位与首次测量都在采样任务里做），因此可以在 app_main 里直接调用。
 *
 * @return
 *   - ESP_OK          总线与器件已挂载，采样任务已启动
 *   - ESP_ERR_*       I2C 总线或器件挂载失败（内部错误，传感器未接也会走到这步）
 *
 * 注意：**传感器没接不返回错误**。器件无响应时采样任务会一直重试，
 * 对外读到的就是「无效」，整机其它功能不受影响。
 */
esp_err_t sht4x_init(void);

/**
 * 取最近一次采样结果。
 *
 * @param temp_c  温度（℃），可为 NULL
 * @param rh_pct  相对湿度（%RH），可为 NULL
 * @return true 表示有有效读数；false 表示尚未采到或上次读取失败
 */
bool sht4x_get_latest(float *temp_c, float *rh_pct);

#ifdef __cplusplus
}
#endif
