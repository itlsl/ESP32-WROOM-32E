/**
 * @file tools.h
 * @brief 模型可见的工具白名单。
 *
 * 这是**安全边界**：模型只能做这张表里列的事。名字不在表里的调用，
 * 连参数都不看就拒绝 —— 参数是模型的原始输出，不可信。
 *
 * 阶段③只有只读工具：模型能看设备状态，不能改任何设置。
 */
#pragma once

#include <stddef.h>

#include "esp_err.h"
#include "llm_body.h"   /* llm_tool_def_t */
#include "llm_sse.h"    /* llm_tool_t */

#ifdef __cplusplus
extern "C" {
#endif

/** 模型可见的工具清单（发给模型的 schema）。 */
extern const llm_tool_def_t g_agent_tools[];

/** 工具个数。 */
extern const size_t g_agent_tool_count;

/**
 * @brief 执行一次工具调用。
 *
 * @param call   模型请求的调用（名字 + 参数）。参数不可信，由本函数自己校验
 * @param result 执行结果写在这里（给模型看的文本）
 * @param result_len result 的长度
 * @return ESP_OK 已执行；ESP_ERR_NOT_FOUND 工具不在白名单里（result 写明原因）
 */
esp_err_t agent_tool_run(const llm_tool_t *call, char *result, size_t result_len);

/**
 * @brief 一轮对话开始时调：把「本轮的需求组号」清零。
 *
 * 一轮对话 = 一个需求组：这一轮里模型建的几条任务在任务栏里显示成一条。
 */
void agent_tools_begin_turn(void);

/**
 * @brief 把设备当前状态写成一段文本。
 *
 * system 提示与 `read_status` 工具共用同一份快照：状态已经放在提示里，
 * 模型多数时候不用先调工具再回答，省一次往返。
 *
 * 只放数字与固定中文，**不放 SSID 之类外部可控的文本** —— 那是注入的入口。
 */
void agent_status_snapshot(char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
