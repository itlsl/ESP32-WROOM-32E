/*
 * tcp_client —— 连本地终端（RK3562）的 TCP 客户端
 *
 * 只做传输：建立连接、按行分帧、收发字节。
 * 不知道「帧里是什么」，那是 tcp_thing 的事。
 *
 * 传输层约定（与终端侧 agent_docs/protocol.md 对齐）：
 *   - 终端是服务器，ESP32 主动连
 *   - 一行一个 JSON 对象，以 '\n' 结束
 *   - 单帧上限 8192 字节
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 单帧最大长度（不含结尾 '\n'），超出视为非法帧并断开 */
#define TCP_CLIENT_FRAME_MAX 8192

/**
 * 下行帧处理回调。每收到一个完整的帧（已去掉结尾 '\n'）调用一次。
 * @param line 帧内容，字符串，调用期间有效
 */
typedef void (*tcp_client_line_handler_t)(const char *line);

/**
 * 连接状态变化回调。
 * @param connected true 表示刚刚连上，false 表示刚刚断开
 */
typedef void (*tcp_client_event_handler_t)(bool connected);

/**
 * 启动客户端任务：连上终端，断了自动退避重连。
 *
 * 连接参数（终端 IP / 端口）来自 Kconfig。WiFi 还没拿到 IP 时任务会一直等着，
 * 不会空转重连。
 *
 * @return ESP_OK 成功；ESP_ERR_NO_MEM 任务创建失败
 */
esp_err_t tcp_client_start(void);

/**
 * 注册下行帧处理回调。必须在 tcp_client_start() 之前调用。
 * @param handler 回调；传 NULL 表示丢弃收到的帧
 */
void tcp_client_set_line_handler(tcp_client_line_handler_t handler);

/**
 * 注册连接状态回调。必须在 tcp_client_start() 之前调用。
 *
 * 刚连上时回调一次（connected=true），断开时回调一次（connected=false）。
 * 上层靠它决定什么时候发 hello、什么时候重发 hello。
 *
 * @param handler 回调；传 NULL 表示不关心连接事件
 */
void tcp_client_set_event_handler(tcp_client_event_handler_t handler);

/**
 * 主动断开与终端的连接。
 *
 * 用于认证被拒这类「连上了但不该继续」的情况：断开后客户端会自动退避重连。
 *
 * @return true 表示确实断开了；false 表示当前没连接
 */
bool tcp_client_disconnect(void);

/**
 * 当前是否已连上终端。
 * @return true 表示 TCP 连接已建立
 */
bool tcp_client_is_connected(void);

/**
 * 发送一帧，函数内部补上结尾 '\n'。
 *
 * 未连接时返回 false，调用方不必自己判断连接状态。
 *
 * @param line 帧内容，不含结尾 '\n'
 * @return true 表示已交给内核；false 表示未连接或发送失败
 */
bool tcp_client_send_line(const char *line);

#ifdef __cplusplus
}
#endif
