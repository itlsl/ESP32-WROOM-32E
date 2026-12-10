/**
 * @file llm.h
 * @brief MiniMax 文本模型客户端：HTTPS 请求 + SSE 流式解析。
 *
 * 只管协议：组请求体、发 HTTPS、逐段吐回增量文本。
 * 不管「问什么」——那是上层（agent）的事。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "llm_body.h" /* llm_message_t / llm_tool_def_t / llm_tool_result_t */
#include "llm_sse.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化（只做本地准备，不联网）。 */
esp_err_t llm_init(void);

/** 是否已配置 API Key。 */
bool llm_has_key(void);

/**
 * @brief 保存 API Key 到 NVS（覆盖旧值）。
 *
 * Key 只存在设备上，不进仓库、不进 sdkconfig。
 */
esp_err_t llm_set_key(const char *key);

/** 读取 API Key。未配置返回 ESP_ERR_NOT_FOUND。 */
esp_err_t llm_get_key(char *out, size_t len);

/** 清除已保存的 API Key。 */
esp_err_t llm_clear_key(void);

/**
 * @brief 取模型健康状态（网页上的状态灯读它）。
 *
 * 语义是「现在能不能问模型」：
 *   ok = true  —— 配置齐全，且最近一次调用/测试没出错；
 *   ok = false —— 确定用不了（没配 Key，或最近一次调用失败），reason 是原因。
 *
 * 状态只存在内存里，重启后按「配没配 Key」重新判定。
 */
void llm_health_get(bool *ok, char *reason, size_t len);

/**
 * @brief 设置模型端点与模型名（存 NVS，覆盖 Kconfig 的默认值）。
 *
 * 换账号体系（国内站 / 国际站）或换模型时不用重新烧固件。
 * 传 NULL 表示「这一项不动」，传空串表示「回到 Kconfig 的默认值」。
 */
esp_err_t llm_set_endpoint(const char *url, const char *model);

/**
 * @brief 取当前生效的端点与模型名。
 *
 * NVS 里没存过时回落到 Kconfig（CONFIG_MZT_LLM_URL / CONFIG_MZT_LLM_MODEL）。
 */
esp_err_t llm_get_endpoint(char *url, size_t url_len, char *model, size_t model_len);

/**
 * @brief 记住网页下拉框选的是哪家厂商（存 NVS）。
 *
 * 只是为了让页面重新打开时能选中同一项 —— 真值是端点与模型名。
 * 传 NULL 表示不动；传空串表示清掉。
 */
esp_err_t llm_set_vendor(const char *vendor);

/** 取厂商标识；没存过返回 ESP_ERR_NOT_FOUND，out 清空。 */
esp_err_t llm_get_vendor(char *out, size_t len);

/**
 * @brief 恢复出厂：清掉整个模型配置（Key、端点、模型名、厂商）。
 *
 * API Key 是用户的账号凭据，恢复出厂必须清掉。
 */
esp_err_t llm_factory_reset(void);

/**
 * @brief 发起一次流式对话，收到一段就回调一段。
 *
 * 阻塞到模型答完（或出错）。调用方要放在自己的任务里跑，
 * 别在 httpd handler 里直接调 —— 那会把整个 Web 服务卡住。
 *
 * @param messages 消息列表（含 system / user / assistant）
 * @param count    消息条数
 * @param on_delta 增量回调，可为 NULL（此时只等完整结果）
 * @param ctx      回调上下文
 * @param err_msg  失败原因，可为 NULL；成功时会被清空
 * @param err_len  err_msg 缓冲长度
 * @return ESP_OK 成功；其它为失败，原因写在 err_msg 里
 */
esp_err_t llm_chat_stream(const llm_message_t *messages, size_t count,
                          llm_delta_cb_t on_delta, void *ctx,
                          char *err_msg, size_t err_len);

/**
 * @brief 带工具的流式对话：模型可以请求调用工具。
 *
 * 与 llm_chat_stream 的区别只有三处：
 *   - 请求里带上 tools 的 schema，模型才知道有哪些工具可用；
 *   - 模型请求调用工具时，on_tool 回调会被调用（流结束时逐个触发）；
 *   - results 里的工具执行结果会被组装成 assistant + tool 消息追加在末尾，
 *     模型就能知道工具到底做了什么。
 *
 * on_tool 拿到的 llm_tool_t.args 是**模型的原始输出，不可信** ——
 * 调用方必须自己校验（名字查白名单、参数查表转换、范围钳制），
 * 不能直接拿去驱动硬件。
 */
esp_err_t llm_chat_stream_tools(const llm_message_t *messages, size_t count,
                                 const llm_tool_def_t *tools, size_t tool_count,
                                 const llm_tool_result_t *results, size_t result_count,
                                 llm_delta_cb_t on_delta, void *ctx,
                                 llm_tool_cb_t on_tool, void *tool_ctx,
                                 char *err_msg, size_t err_len);

/**
 * @brief 连通性测试：发一条极简请求，看模型通不通。
 *
 * key / url / model 传 NULL（或空串）就用设备里存的；
 * 传了值就用传的值，**不落盘** —— 可以在保存之前先试。
 *
 * 成功时 reply 写模型的回复，失败时 err_msg 写人话原因。
 * 注意：这是**阻塞**调用（最长 10 秒），别放在 httpd handler 里当实时接口用。
 */
esp_err_t llm_test(const char *key, const char *url, const char *model,
                   char *reply, size_t reply_len, char *err_msg, size_t err_len);

#ifdef __cplusplus
}
#endif
