/**
 * @file llm_body.h
 * @brief 组 chat/completions 请求体（**纯逻辑**，不依赖 ESP-IDF，可在主机上做单元测试）。
 *
 * 为什么不用 cJSON 建树再打印：见 llm_body.c 开头的说明。
 *
 * 这三个协议类型（消息 / 工具定义 / 工具结果）原来放在 llm.h 里，
 * 但 llm.h 依赖 esp_err.h，主机上编不了 —— 搬到这里，请求体的组装
 * 才能脱离设备单独测。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 一条对话消息。 */
typedef struct {
    const char *role;    /**< "system" / "user" / "assistant" */
    const char *content; /**< UTF-8 文本 */
} llm_message_t;

/** 一个工具的定义（发给模型的 schema）。 */
typedef struct {
    const char *name;        /**< 工具名 */
    const char *description; /**< 给模型看的说明 */
    const char *parameters;  /**< 参数的 JSON Schema 串（原始 JSON，不转义） */
} llm_tool_def_t;

/**
 * @brief 一次工具调用的执行结果（回填给模型）。
 *
 * 模型请求调用工具 → 上层执行 → 把结果用这个结构交回来，
 * llm 层负责组装成模型能看懂的 assistant + tool 消息对。
 */
typedef struct {
    const char *id;        /**< 对应哪一次调用（模型给的 id） */
    const char *name;      /**< 工具名 */
    const char *arguments; /**< 模型请求时的参数，要原样回显 */
    const char *result;    /**< 执行结果：成功描述，或被拒绝的原因 */
} llm_tool_result_t;

/**
 * @brief 请求体的字节上限。
 *
 * 超过就明确报错，不发出去 —— 发了也是残缺的 body，
 * 服务端会一直等，表现为「模型服务没回话」，比直接报错难查得多。
 */
#define LLM_BODY_MAX 12288

/**
 * @brief 组一个 OpenAI 兼容的 chat/completions 请求体。
 *
 * 组出来的东西和 cJSON 版本完全同构：
 *   model / max_completion_tokens / tools / messages / stream:true
 * messages 里除了普通消息，还会追加工具结果对应的
 * assistant(tool_calls) + tool(结果) 消息对。
 *
 * @param model   模型名
 * @param max_tokens 输出上限
 * @param messages 消息列表（至少一条）
 * @param count    消息条数
 * @param tools    工具定义；NULL 或 count 为 0 表示不带工具
 * @param tool_count 工具个数
 * @param results  工具执行结果；NULL 或 0 表示没有
 * @param result_count 结果条数
 * @param out_len  实际长度（可为 NULL）
 * @param err      失败原因（可为 NULL）；失败时指向一个字符串常量
 * @return 组好的请求体（调用者负责 free()），失败返回 NULL
 */
char *llm_body_build(const char *model, int max_tokens,
                      const llm_message_t *messages, size_t count,
                      const llm_tool_def_t *tools, size_t tool_count,
                      const llm_tool_result_t *results, size_t result_count,
                      size_t *out_len, const char **err);

#ifdef __cplusplus
}
#endif
