/*
 * tcp_thing —— GreenPod 终端协议层
 *
 * 负责把 zone_ctrl / scheduler 的状态按协议打包上行，
 * 把终端下发的指令落到 zone_ctrl / scheduler 上。
 *
 * 协议契约见终端侧 agent_docs/protocol.md（JSON Lines，一行一帧）。
 * 传输由 tcp_client 负责，本组件只管帧的内容。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 启动协议层：注册帧处理回调并启动 TCP 客户端。
 *
 * 连接建立后会自动发 hello 帧；之后由 tcp_thing_report() 周期上报状态。
 *
 * @return ESP_OK 成功
 */
esp_err_t tcp_thing_start(void);

/**
 * 上报一次全量状态（state 帧），并按节奏附带心跳。
 *
 * 未连接时什么都不做。调用方按固定周期调用即可（5 秒一次）。
 */
void tcp_thing_report(void);

/**
 * 当前是否已连上终端。
 */
bool tcp_thing_is_connected(void);

#ifdef __cplusplus
}
#endif
