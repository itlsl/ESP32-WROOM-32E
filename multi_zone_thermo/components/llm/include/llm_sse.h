/**
 * @file llm_sse.h
 * @brief SSE 增量解析（纯逻辑，不依赖 ESP-IDF，可单独在主机上做单元测试）。
 *
 * 解析的是 MiniMax 原生 v2 接口的流式响应：
 *   data: {"choices":[{"index":0,"delta":{"content":"你好"}}], ...}
 *   data: {"choices":[{"index":0,"finish_reason":"stop","message":{"content":"全文"}}], ...}
 *   data: [DONE]
 * 错误也走同一套信封，在 base_resp.status_msg / error.message 里。
 *
 * ⚠️ 错误体**不一定**带 "data: " 前缀 —— 参数非法时服务端直接吐裸 JSON。
 * 所以「不是 data: 开头」不等于「可以忽略」，这里对裸 JSON 也做一次解析。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 增量回调：每收到一段新正文就调一次。 */
typedef void (*llm_delta_cb_t)(const char *text, size_t len, void *ctx);

/** 单条 SSE 行的最长字节数。 */
#define LLM_SSE_LINE_MAX 2048

/** 工具名 / 参数 / 调用 id 的字节上限。 */
#define LLM_SSE_TOOL_NAME_MAX 32
#define LLM_SSE_TOOL_ARGS_MAX 512
#define LLM_SSE_TOOL_ID_MAX 48

/** 一轮里最多记几个工具调用（模型一次能返回多个）。 */
#define LLM_SSE_TOOL_MAX 4

/**
 * @brief 一次工具调用。
 *
 * 参数 args 是模型的原始输出 —— **不可信输入**。调用方必须自己校验，
 * 不能直接拿去驱动硬件。
 */
typedef struct {
    char name[LLM_SSE_TOOL_NAME_MAX]; /**< 工具名 */
    char args[LLM_SSE_TOOL_ARGS_MAX]; /**< 参数（JSON 串） */
    char id[LLM_SSE_TOOL_ID_MAX];     /**< 调用 id，回填结果时要用 */
    bool overflow;                    /**< 参数太长被截断 —— 调用方应当拒绝执行 */
} llm_tool_t;

/** 工具回调：模型请求调用工具时调一次（每轮流结束时触发）。 */
typedef void (*llm_tool_cb_t)(const llm_tool_t *tool, void *ctx);

/** 工具分片的原始内容回调（调试用，可为 NULL）。 */
typedef void (*llm_tool_raw_cb_t)(const char *raw_json, void *ctx);

/** 解析器状态（一次请求一个，调用者自己分配）。 */
typedef struct {
    llm_delta_cb_t cb;
    void *ctx;
    llm_tool_cb_t tool_cb;
    void *tool_ctx;
    llm_tool_raw_cb_t tool_raw_cb; /**< 调试：原始 tool_calls 分片 */
    void *tool_raw_ctx;
    int tool_raw_count;             /**< 已经回调过几次（防刷爆日志） */
    bool done;       /**< 见到 data: [DONE] */
    bool got_delta;  /**< 已经收到过增量正文 */
    long status_code; /**< base_resp.status_code（0 = 正常，非 0 = 出错） */
    char err[128];   /**< 流里带回来的错误信息（比如余额不足） */
    char line[LLM_SSE_LINE_MAX];
    size_t line_len;
    /* ---- 工具调用（流式拼完才是完整的） ---- */
    llm_tool_t tools[LLM_SSE_TOOL_MAX];
    size_t tool_count;     /**< 实际收到的工具调用个数 */
    bool tool_overflow;    /**< 超过上限，有调用被丢掉 */
    bool tool_emitted;     /**< 工具回调已经发过了（防重复） */
} llm_sse_t;

/** 初始化解析器（不带工具回调）。 */
void llm_sse_init(llm_sse_t *p, llm_delta_cb_t cb, void *ctx);

/** 初始化解析器（带工具回调）。 */
void llm_sse_init_tools(llm_sse_t *p, llm_delta_cb_t cb, void *ctx,
                        llm_tool_cb_t tool_cb, void *tool_ctx);

/** 设置工具分片的原始内容回调（调试用，可为 NULL）。 */
void llm_sse_set_tool_raw_cb(llm_sse_t *p, llm_tool_raw_cb_t cb, void *ctx);

/** 把新到的字节喂进去（内部按行切分）。 */
void llm_sse_feed(llm_sse_t *p, const char *data, size_t len);

/**
 * @brief 收尾：把缓冲区里剩下的那半行也处理掉。
 *
 * 必须调用 —— 服务端的响应**不一定**以换行结尾
 * （比如鉴权失败时它直接吐一段裸 JSON，没有结尾换行），
 * 不收尾的话那一行会被丢掉，错误信息就丢了。
 */
void llm_sse_finish(llm_sse_t *p);

/**
 * @brief 从错误响应体里挑出人话。
 *
 * 支持两种形态：
 *   OpenAI 兼容端点：{"error":{"message":"insufficient balance (1008)"}}
 *   原生 v2 端点：    {"base_resp":{"status_msg":"insufficient balance"}}
 * 挑不出就原样返回 body。
 */
void llm_sse_extract_error(const char *body, char *out, size_t out_len);

/**
 * @brief 从错误响应体里取出状态码（base_resp.status_code）。
 *
 * 取不到就返回 0（0 也表示「没有错误」）。
 */
long llm_sse_error_code(const char *body);

#ifdef __cplusplus
}
#endif
