/*
 * web_server —— HTTP 服务
 *
 * 一个 httpd 同时承担三个角色：
 *   - 配网页面（未配网时）：手机连上 SoftAP 后浏览器访问热点地址
 *   - 远程控温页面（配网后）：手机/电脑在同一路由器下访问设备 IP
 *   - captive portal 劫持：把手机的联网探测请求 302 到热点地址
 *
 * 主面板的数据全部来自 zone_ctrl，本组件只读不存；整机共用一个目标温度。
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
 *   GET  /            配网页面 / 连接中页 / 成功页 / 主面板（按当前状态自动切换）
 *   POST /wifi        提交 WiFi 凭据（ssid、password）
 *   GET  /wifi-setup  「切换 WiFi」入口，返回配网页面（只换网络，不问使用方式）
 *   GET  /setup       带「使用方式」二选一的配网页（首次配网、本地模式切回联网）
 *   GET  /wifi-cancel 放弃切换，302 跳回 /
 *   POST /login       提交 u / p。带 ?local=1 时表示用户选了「仅本地使用」，
 *                     登录成功后设备切到本地模式（只开热点、不连路由器）
 *   GET  /api/status  JSON 状态：页面状态、各温区温度与加热状态、目标温度、
 *                     模式、整机开关、连接状态、SSID、IP、MQTT 状态、本地模式标志、
 *                     环境温湿度（envT / envH / envOk）
 *   GET  /api/scan    JSON：附近 WiFi 热点列表（scanning 标志表示还在扫）
 *   GET  /api/target  JSON：?value=<x> 设置整机目标温度（℃）
 *   GET  /api/mode    JSON：?mode=<n> 设置模式（0 自动 / 3 制热 / 5 节能）
 *   GET  /api/power   JSON：?on=<0|1> 整机温控总开关
 *   GET/HEAD 通配     captive portal 劫持，未注册路径 302 到热点地址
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
 * 取当前各温区实测温度（单位 ℃）。
 *
 * @param out      数组，长度至少 web_server_zone_count()
 * @param max      数组长度
 * @return 实际写入的个数
 */
int web_server_get_temperatures(float *out, int max);

/** 温区数量 */
int web_server_zone_count(void);

/** 设置整机目标温度（℃） */
void web_server_set_target(float target);

/** 取整机目标温度（℃） */
float web_server_get_target(void);

#ifdef __cplusplus
}
#endif
