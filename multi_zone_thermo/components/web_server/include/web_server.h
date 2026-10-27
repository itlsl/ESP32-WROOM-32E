/*
 * web_server —— HTTP 服务
 *
 * 一个 httpd 同时承担两个角色：
 *   - 配网页面（未配网时）：手机连上 SoftAP 后浏览器访问 192.168.4.1
 *   - 远程控温页面（配网后）：手机/电脑在同一路由器下访问设备 IP
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 启动 HTTP 服务。
 *
 * 注册的路由：
 *   GET  /            配网页面 / 连接成功页 / 数据与配置面板（按当前状态自动切换）
 *   POST /wifi        提交 WiFi 凭据（SSID、password）
 *   GET  /api/status  JSON 状态：页面状态、各温区温度、连接状态、MQTT 状态
 *   GET  /api/scan    JSON：附近 WiFi 热点列表
 *   GET  /api/zone    JSON 控制：?zone=<n>&target=<x> 设置目标温度
 */
esp_err_t web_server_start(void);

/**
 * 通知 Web 层「已连上路由器」—— 页面从配网流程切换到成功页，3 秒后进入主面板。
 * 由上层在 WiFi 连接成功的回调里调用。
 */
void web_server_notify_connected(void);

/**
 * 通知 Web 层「WiFi 已断开」—— 页面退回配网页面。
 */
void web_server_notify_disconnected(void);

/**
 * 取当前各温区温度（单位 0.1℃），由上层填入。
 * @param out      数组，长度至少 web_server_zone_count()
 * @param max      数组长度
 * @return 实际写入的个数
 */
int web_server_get_temperatures(float *out, int max);

/**
 * 灌入各温区当前温度（℃）。
 * @param temps 温度数组
 * @param n     数组中的有效个数
 */
void web_server_set_temperatures(const float *temps, int n);

/** 温区数量 */
int web_server_zone_count(void);

/** 设置某温区目标温度（单位 0.1℃） */
void web_server_set_target(int zone, float target);

/** 取某温区目标温度（单位 0.1℃） */
float web_server_get_target(int zone);

#ifdef __cplusplus
}
#endif
