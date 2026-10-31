/*
 * aliyun_thing —— 阿里云物模型（TSL）与设备内部状态的映射层
 *
 * 设备侧的唯一状态源是 zone_ctrl（温控状态机）和 scheduler（定时表）。
 * 本组件只做翻译：把 zone_ctrl / scheduler 的状态打包成 ALINK JSON 上报，
 * 把云端下发的属性写回 zone_ctrl / scheduler。
 *
 * 物模型对应关系：
 *   targetTemp   float  读写  整机目标温度（℃）
 *   powerSwitch  bool   读写  总开关
 *   mode         int    读写  运行模式 0自动/2制冷/3制热/4通风/5节能
 *   maxTarget    float  读写  目标温度上限（℃）
 *   enabledMask  int    读写  启用哪些温室，bit0~bit5
 *   temp1~temp6  float  只读  各路当前温度（℃）
 *   heater1~6    bool   只读  各路继电器实际吸合状态
 *   manual1~6    int    读写  手动接管 0自动/1强制加热/2强制断开
 *   schedule     array  读写  定时表，最多 8 条
 *
 * heater（实际状态）与 manual（接管指令）必须分开：
 * 若把 heater 做成可写，App 写「关」之后设备仍会因温度低于目标而吸合，
 * 回读又是「开」，写与读互相打架。
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 初始化物模型映射层：注册云端下行报文的处理回调。
 *
 * @return ESP_OK 成功
 */
esp_err_t aliyun_thing_init(void);

/**
 * 上报一次全部物模型属性。
 *
 * 整个设备的所有属性打包成一条 ALINK JSON 发出去，不要一个属性一条 ——
 * 云端对单设备的上报频率有限制。
 *
 * @return ESP_OK 成功；未连接返回 ESP_ERR_INVALID_STATE
 */
esp_err_t aliyun_thing_report(void);

#ifdef __cplusplus
}
#endif
