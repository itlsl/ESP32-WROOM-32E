/**
 * @file agent.h
 * @brief 会话编排：把用户的提问变成一次带工具的模型对话。
 *
 * 只做编排：拼 system 提示、带上历史、调用 llm、执行模型要的工具、把结果回填给模型。
 * 协议细节在 `llm`，工具白名单在 `tools.c`。
 *
 * 所有耗时操作都在 `agent` 自己的任务里跑，调用方（httpd）只管投递提问和取快照。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 一次提问的字节上限（UTF-8，中文一个字 3 字节）。 */
#define AGENT_QUESTION_MAX  512

/** 一次回复的字节上限。 */
#define AGENT_REPLY_MAX     3072

/** 保留多少轮历史（一问一答算一轮）。会话历史只在内存，重启清空。 */
#define AGENT_HISTORY_MAX   4

/** 一条历史消息的字节上限。 */
#define AGENT_HISTORY_ITEM_MAX  384

/**
 * @brief 一次回复的快照（网页轮询取的就是它）。
 *
 * 整个结构体约 3KB，**放静态区** —— httpd 的栈只有 6KB，
 * 放在 handler 的局部变量里会爆。
 */
typedef struct {
    char text[AGENT_REPLY_MAX];  /**< 至今收到的回复正文（流式累加） */
    char notify[256];            /**< 任务通知（任务执行完、冲突…），取走即清空 */
    bool done;                   /**< 这一次回答完了 */
    bool error;                  /**< 出错了（text 里是人话原因） */
    bool active;                 /**< 正在回答中 */
} agent_reply_t;

/** 初始化：建队列、锁与会话任务。只做本地准备，不联网。 */
esp_err_t agent_init(void);

/**
 * @brief 投递一次提问。
 *
 * 上一条还没答完时拒绝 —— 一次只允许一个提问。
 *
 * @param text 提问内容（UTF-8）
 * @return ESP_OK 已受理；ESP_ERR_INVALID_STATE 上一条还在回答；ESP_ERR_INVALID_ARG 太长或为空
 */
esp_err_t agent_ask(const char *text);

/**
 * @brief 取当前回复的快照。
 *
 * @param out 调用方提供的缓冲
 */
void agent_poll(agent_reply_t *out);

/** 清空历史与当前回复（网页上的「清空会话」）。正在回答时什么都不做。 */
void agent_clear(void);

/**
 * @brief 往会话里冒一条通知（任务执行完、冲突、熔断…）。
 *
 * 通知是**独立于对话**的：它出现在会话页上，但不进模型的历史 ——
 * 模型下一轮看到的是「设备状态」，不是「用户跟它说过什么」。
 *
 * 最多留 256 字节，攒多了丢掉最旧的。
 */
void agent_notify(const char *text);

#ifdef __cplusplus
}
#endif
