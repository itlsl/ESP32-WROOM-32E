/**
 * @file llm_body.c
 * @brief 组 chat/completions 请求体 —— **手拼字符串，不建 cJSON 树**。
 *
 * ## 为什么手拼（2026-12-03 换掉 cJSON 的原因）
 *
 * cJSON 的用法是「建树 → cJSON_PrintUnformatted 打印成串」，两段都要内存：
 *
 *   - 树：几百个小分配（每个内容一份、每个节点一个），把堆切得很碎；
 *   - 打印缓冲：**翻倍**式增长（256 → 512 → … → 8192 → **16384**）。
 *
 * 设备上总堆只有 50KB 出头，最大连续块 19KB。请求体恰好压在 8KB 附近
 * （system 提示约 4KB + 工具定义 2.3KB + 历史 1.6KB），对话稍长就越过 8KB，
 * 打印缓冲就要翻到 **16KB 连续块** —— 建树已经把堆切碎，16KB 申请不到，
 * cJSON 返回 NULL，表现为「请求体组装失败」。
 * 而且一旦越过 8KB 就**永久失败**（历史不清空，请求体一直那么大），
 * 连「您好」这种小请求也发不出去。
 *
 * 手拼只有一块内存：请求体本身（约 9KB），一次分配、一次成型。
 * 既不建树（不切碎堆），也不翻倍（不要 16KB 连续块）。
 *
 * ## 怎么保证不写超
 *
 * 先算**精确**的总长，再一次性 malloc，然后照着同一套长度公式往里写。
 * 写的时候每一步都检查边界；长度公式和写入对不上时立刻报错返回 NULL
 * （宁可不发，也别发一个残缺的 body）。
 * 两遍的一致性由主机端单元测试盯着（test/test_body.c）。
 */
#include "llm_body.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** 字面量的字节数（去掉结尾的 '\0'）。 */
#define LIT(s) (sizeof(s) - 1)

/* ---------------------------------------------------------------- 转义 */

/**
 * @brief 一个字节转义成 JSON 字符串后要占几个字节。
 *
 * 和 w_escaped() 一一对应 —— 两个必须一起改。
 */
static size_t esc_one(unsigned char c)
{
    switch (c) {
    case '"':
    case '\\':
    case '\n':
    case '\r':
    case '\t':
    case '\b':
    case '\f':
        return 2;
    default:
        /* 其余控制字符用 \u00xx（6 字节）；>= 0x20 的原样带过
           （中文是 UTF-8 多字节，每个都原样保留）。 */
        return (c < 0x20) ? 6 : 1;
    }
}

/** 整段文本转义后的字节数（不含两端的引号）。 */
static size_t escaped_len(const char *in)
{
    size_t n = 0;
    if (in == NULL) {
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        n += esc_one(*p);
    }
    return n;
}

/* ---------------------------------------------------------------- 写入器 */

/** 带边界检查的写入器：写不下就记 overflow，绝不越界。 */
typedef struct {
    char *buf;
    size_t cap; /**< 可写字节数（不含结尾的 '\0'） */
    size_t pos;
    bool overflow;
} writer_t;

static void w_bytes(writer_t *w, const char *s, size_t n)
{
    if (w->overflow) {
        return;
    }
    if (w->pos + n > w->cap) {
        w->overflow = true;
        return;
    }
    memcpy(w->buf + w->pos, s, n);
    w->pos += n;
}

static void w_str(writer_t *w, const char *s)
{
    w_bytes(w, s, strlen(s));
}

/** 把文本转义后写进去（不带引号，引号由调用处的固定片段提供）。 */
static void w_escaped(writer_t *w, const char *in)
{
    if (in == NULL) {
        return;
    }
    static const char hex[] = "0123456789abcdef";
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        unsigned char c = *p;
        char tmp[6];
        size_t n;
        switch (c) {
        case '"':  tmp[0] = '\\'; tmp[1] = '"';  n = 2; break;
        case '\\': tmp[0] = '\\'; tmp[1] = '\\'; n = 2; break;
        case '\n': tmp[0] = '\\'; tmp[1] = 'n';  n = 2; break;
        case '\r': tmp[0] = '\\'; tmp[1] = 'r';  n = 2; break;
        case '\t': tmp[0] = '\\'; tmp[1] = 't';  n = 2; break;
        case '\b': tmp[0] = '\\'; tmp[1] = 'b';  n = 2; break;
        case '\f': tmp[0] = '\\'; tmp[1] = 'f';  n = 2; break;
        default:
            if (c < 0x20) {
                tmp[0] = '\\'; tmp[1] = 'u'; tmp[2] = '0'; tmp[3] = '0';
                tmp[4] = hex[(c >> 4) & 0xF];
                tmp[5] = hex[c & 0xF];
                n = 6;
            } else {
                tmp[0] = (char)c;
                n = 1;
            }
            break;
        }
        w_bytes(w, tmp, n);
    }
}

/* ---------------------------------------------------------------- 片段 */

/*
 * 下面每组「算长度的函数」和「写出去的函数」必须成对出现：
 * 前者决定 malloc 多少，后者决定写多少。两者不一致会被下面的自检抓住。
 */

/** 一条消息 {"role":"...","content":"..."} 的长度。 */
static size_t msg_len(const char *role, const char *content)
{
    return LIT("{\"role\":\"") + escaped_len(role) +
           LIT("\",\"content\":\"") + escaped_len(content) +
           LIT("\"}");
}

static void msg_put(writer_t *w, const char *role, const char *content)
{
    w_str(w, "{\"role\":\"");
    w_escaped(w, role);
    w_str(w, "\",\"content\":\"");
    w_escaped(w, content);
    w_str(w, "\"}");
}

/** 一个工具定义的长度。 */
static size_t tool_len(const llm_tool_def_t *t)
{
    return LIT("{\"type\":\"function\",\"function\":{\"name\":\"") + escaped_len(t->name) +
           LIT("\",\"description\":\"") + escaped_len(t->description) +
           LIT("\",\"parameters\":") + (t->parameters != NULL ? strlen(t->parameters) : 0) +
           LIT("}}");
}

static void tool_put(writer_t *w, const llm_tool_def_t *t)
{
    w_str(w, "{\"type\":\"function\",\"function\":{\"name\":\"");
    w_escaped(w, t->name);
    w_str(w, "\",\"description\":\"");
    w_escaped(w, t->description);
    w_str(w, "\",\"parameters\":");
    if (t->parameters != NULL) {
        w_str(w, t->parameters);
    }
    w_str(w, "}}");
}

/** 一个 tool_call 的长度。 */
static size_t toolcall_len(const llm_tool_result_t *r)
{
    return LIT("{\"id\":\"") + escaped_len(r->id) +
           LIT("\",\"type\":\"function\",\"function\":{\"name\":\"") + escaped_len(r->name) +
           LIT("\",\"arguments\":\"") + escaped_len(r->arguments) +
           LIT("\"}}");
}

static void toolcall_put(writer_t *w, const llm_tool_result_t *r)
{
    w_str(w, "{\"id\":\"");
    w_escaped(w, r->id);
    w_str(w, "\",\"type\":\"function\",\"function\":{\"name\":\"");
    w_escaped(w, r->name);
    w_str(w, "\",\"arguments\":\"");
    w_escaped(w, r->arguments);
    w_str(w, "\"}}");
}

/** assistant(tool_calls) 消息的长度。 */
static size_t assistant_len(const llm_tool_result_t *results, size_t n)
{
    size_t total = LIT("{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[");
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            total += 1; /* 逗号 */
        }
        total += toolcall_len(&results[i]);
    }
    return total + LIT("]}");
}

static void assistant_put(writer_t *w, const llm_tool_result_t *results, size_t n)
{
    w_str(w, "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[");
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            w_str(w, ",");
        }
        toolcall_put(w, &results[i]);
    }
    w_str(w, "]}");
}

/** 一条工具结果消息的长度。 */
static size_t toolmsg_len(const llm_tool_result_t *r)
{
    return LIT("{\"role\":\"tool\",\"tool_call_id\":\"") + escaped_len(r->id) +
           LIT("\",\"content\":\"") + escaped_len(r->result) +
           LIT("\"}");
}

static void toolmsg_put(writer_t *w, const llm_tool_result_t *r)
{
    w_str(w, "{\"role\":\"tool\",\"tool_call_id\":\"");
    w_escaped(w, r->id);
    w_str(w, "\",\"content\":\"");
    w_escaped(w, r->result);
    w_str(w, "\"}");
}

/* ---------------------------------------------------------------- 组装 */

char *llm_body_build(const char *model, int max_tokens,
                     const llm_message_t *messages, size_t count,
                     const llm_tool_def_t *tools, size_t tool_count,
                     const llm_tool_result_t *results, size_t result_count,
                     size_t *out_len, const char **err)
{
    if (err != NULL) {
        *err = NULL;
    }
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (model == NULL || messages == NULL || count == 0) {
        if (err != NULL) {
            *err = "请求体组装失败：参数不对";
        }
        return NULL;
    }

    char num[16];
    int nn = snprintf(num, sizeof(num), "%d", max_tokens);
    size_t num_len = (nn > 0 && (size_t)nn < sizeof(num)) ? (size_t)nn : 0;

    const bool with_tools = (tools != NULL && tool_count > 0);
    const bool with_results = (results != NULL && result_count > 0);

    /* ---- 第一遍：算总长 ---- */
    size_t msgs_len = 0;
    size_t n_msgs = 0;
    for (size_t i = 0; i < count; i++) {
        msgs_len += msg_len(messages[i].role, messages[i].content);
        n_msgs++;
    }
    if (with_results) {
        msgs_len += assistant_len(results, result_count);
        n_msgs++;
        for (size_t i = 0; i < result_count; i++) {
            msgs_len += toolmsg_len(&results[i]);
            n_msgs++;
        }
    }

    size_t total = LIT("{");
    total += LIT("\"model\":\"") + escaped_len(model) + LIT("\",");
    total += LIT("\"max_completion_tokens\":") + num_len;
    if (with_tools) {
        total += LIT(",\"tools\":[");
        for (size_t i = 0; i < tool_count; i++) {
            if (i > 0) {
                total += 1;
            }
            total += tool_len(&tools[i]);
        }
        total += 1; /* ] */
    }
    total += LIT(",\"messages\":[");
    total += msgs_len;
    if (n_msgs > 1) {
        total += n_msgs - 1; /* 消息之间的逗号 */
    }
    total += 1; /* ] */
    total += LIT(",\"stream\":true}");
    total += 1; /* 结尾的 '\0' */

    const size_t body_len = total - 1;
    if (body_len >= LLM_BODY_MAX) {
        if (err != NULL) {
            *err = "请求体太大：会话太长了，清空历史或新建会话再试";
        }
        return NULL;
    }

    char *buf = malloc(total);
    if (buf == NULL) {
        if (err != NULL) {
            *err = "请求体组装失败：内存不够";
        }
        return NULL;
    }

    /* ---- 第二遍：照着同一套长度公式写 ---- */
    writer_t w = {.buf = buf, .cap = body_len, .pos = 0, .overflow = false};

    w_str(&w, "{");
    w_str(&w, "\"model\":\"");
    w_escaped(&w, model);
    w_str(&w, "\",");
    w_str(&w, "\"max_completion_tokens\":");
    w_str(&w, num);
    if (with_tools) {
        w_str(&w, ",\"tools\":[");
        for (size_t i = 0; i < tool_count; i++) {
            if (i > 0) {
                w_str(&w, ",");
            }
            tool_put(&w, &tools[i]);
        }
        w_str(&w, "]");
    }
    w_str(&w, ",\"messages\":[");
    for (size_t i = 0; i < count; i++) {
        if (i > 0) {
            w_str(&w, ",");
        }
        msg_put(&w, messages[i].role, messages[i].content);
    }
    if (with_results) {
        w_str(&w, ",");
        assistant_put(&w, results, result_count);
        for (size_t i = 0; i < result_count; i++) {
            w_str(&w, ",");
            toolmsg_put(&w, &results[i]);
        }
    }
    w_str(&w, "]");
    w_str(&w, ",\"stream\":true}");
    buf[w.pos] = '\0';

    /* 长度公式和实际写入必须严丝合缝 —— 对不上说明上面改漏了，
       这种情况下宁可报错也不发一个残缺的 body。 */
    if (w.overflow || w.pos != body_len) {
        free(buf);
        if (err != NULL) {
            *err = "请求体组装失败：长度对不上";
        }
        return NULL;
    }

    if (out_len != NULL) {
        *out_len = body_len;
    }
    return buf;
}
