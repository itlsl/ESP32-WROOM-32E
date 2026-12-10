/**
 * @file llm_sse.c
 * @brief SSE 增量解析实现。
 *
 * 只有 cJSON 一个依赖，纯逻辑 —— 主机上可以直接编译这段做单元测试
 * （见 test/ 目录）。
 */
#include "llm_sse.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

void llm_sse_init_tools(llm_sse_t *p, llm_delta_cb_t cb, void *ctx,
                        llm_tool_cb_t tool_cb, void *tool_ctx)
{
    memset(p, 0, sizeof(*p));
    p->cb = cb;
    p->ctx = ctx;
    p->tool_cb = tool_cb;
    p->tool_ctx = tool_ctx;
}

void llm_sse_init(llm_sse_t *p, llm_delta_cb_t cb, void *ctx)
{
    llm_sse_init_tools(p, cb, ctx, NULL, NULL);
}

void llm_sse_set_tool_raw_cb(llm_sse_t *p, llm_tool_raw_cb_t cb, void *ctx)
{
    if (p == NULL) {
        return;
    }
    p->tool_raw_cb = cb;
    p->tool_raw_ctx = ctx;
}

/* ---------------------------------------------------------------- 工具调用 */

/** 追加一段文本到目标串尾部；超长就记溢出并截断。 */
static void append_bounded(char *dst, size_t cap, const char *src, bool *overflow)
{
    size_t used = strlen(dst);
    size_t room = cap - used - 1;
    size_t len = strlen(src);
    if (len > room) {
        len = room;
        if (overflow != NULL) {
            *overflow = true;
        }
    }
    memcpy(dst + used, src, len);
    dst[used + len] = '\0';
}

/** 拷贝一段文本到目标串；超长就截断。 */
static void copy_bounded(char *dst, size_t cap, const char *src)
{
    size_t len = strlen(src);
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/**
 * 累积一个工具调用的分片。
 *
 * 流式下工具调用是分几片来的：id 和 name 一般只在第一片，
 * function.arguments 一片一片往长。缺哪片都不算数。
 */
static void accumulate_tool(llm_sse_t *p, cJSON *tc)
{
    cJSON *idx = cJSON_GetObjectItem(tc, "index");
    int index = cJSON_IsNumber(idx) ? (int)idx->valuedouble : 0;
    if (index < 0 || index >= LLM_SSE_TOOL_MAX) {
        p->tool_overflow = true;
        return;
    }
    llm_tool_t *t = &p->tools[index];

    cJSON *id_obj = cJSON_GetObjectItem(tc, "id");
    if (cJSON_IsString(id_obj) && id_obj->valuestring != NULL && t->id[0] == '\0') {
        snprintf(t->id, sizeof(t->id), "%s", id_obj->valuestring);
    }

    cJSON *fn = cJSON_GetObjectItem(tc, "function");
    if (!cJSON_IsObject(fn)) {
        return;
    }

    cJSON *name_obj = cJSON_GetObjectItem(fn, "name");
    if (cJSON_IsString(name_obj) && name_obj->valuestring != NULL) {
        const char *name = name_obj->valuestring;
        size_t cur = strlen(t->name);
        if (cur == 0) {
            snprintf(t->name, sizeof(t->name), "%s", name);
            p->tool_count++;
        } else if (strcmp(t->name, name) == 0) {
            /* 重复发了同一个名字 —— 忽略，别拼成 "set_relayset_relay" */
        } else if (strncmp(name, t->name, cur) == 0) {
            /* 新的是当前的前缀扩展（"set_relay" → "set_relay_2"）：换掉 */
            snprintf(t->name, sizeof(t->name), "%s", name);
        } else {
            /* name 被拆成几片依次送来（"set_" + "relay"）：按顺序拼上 */
            append_bounded(t->name, sizeof(t->name), name, NULL);
        }
    }

    cJSON *args_obj = cJSON_GetObjectItem(fn, "arguments");
    if (cJSON_IsString(args_obj) && args_obj->valuestring != NULL) {
        const char *a = args_obj->valuestring;
        if (a[0] == '\0') {
            /* 占位分片：MiniMax 先发一条 arguments 为空的 */
        } else {
            /* 分不清「完整的一份」还是「真增量」时，用「拼起来是不是合法 JSON」判断：
               拼得起来 → 是增量（OpenAI 那样），接在后面；
               拼不起来 → 还要再看这一片**自己**是不是合法 JSON：
                 · 自己合法 → 它是新的一份完整内容，覆盖掉前面的（MiniMax 三段式：
                   arguments 空 → 完整 → 整条再来一遍）；
                 · 自己也不合法 → 它是还没拼完的增量片段，接着往后接
                   （OpenAI 兼容接口的流式分片，每一片单独看都不是完整 JSON）。
               少了后一条，OpenAI 兼容接口的增量会被一片片覆盖掉，
               最后只剩最后一片（比如一个 "}"），参数直接报废。 */
            char merged[LLM_SSE_TOOL_ARGS_MAX * 2];
            snprintf(merged, sizeof(merged), "%s%s", t->args, a);
            /* 注意用 ParseWithOpts 且要求「必须消费完整个串」——
               普通 cJSON_Parse 会忽略尾部的垃圾，于是「{}{}」也能解析成功，
               判断就失效了（这正是 MiniMax 三段式踩过的坑）。 */
            cJSON *probe = cJSON_ParseWithOpts(merged, NULL, 1);
            if (probe != NULL) {
                cJSON_Delete(probe);
                bool ovf = false;
                append_bounded(t->args, sizeof(t->args), a, &ovf);
                if (ovf) {
                    /* 模型输出不可信 —— 参数串再长也不许无限涨 */
                    t->overflow = true;
                    p->tool_overflow = true;
                }
            } else {
                /* 「这一片自己就是完整的一份」—— 判据不能只看「能不能解析」：
                   增量分片正好是 "1"、"true"、"\"x\"" 这种的时候**也是合法 JSON**，
                   会被误当成完整的一份而把前面攒的全覆盖掉（真踩过：标题里的
                   "1分钟" 正好被切成独立一片，参数只剩 "1}"）。
                   工具参数完整的时候一定是个对象，所以再要求它以 '{' 开头。 */
                cJSON *single = (a[0] == '{') ? cJSON_ParseWithOpts(a, NULL, 1) : NULL;
                if (single != NULL) {
                    cJSON_Delete(single);
                    size_t len = strlen(a);
                    if (len >= sizeof(t->args)) {
                        t->overflow = true;
                        p->tool_overflow = true;
                    }
                    copy_bounded(t->args, sizeof(t->args), a);
                } else {
                    /* 增量片段，接着接 */
                    bool ovf = false;
                    append_bounded(t->args, sizeof(t->args), a, &ovf);
                    if (ovf) {
                        t->overflow = true;
                        p->tool_overflow = true;
                    }
                }
            }
        }
    }
}

/** 把攒好的工具调用交给上层（每轮流只发一次）。 */
static void emit_tools(llm_sse_t *p)
{
    if (p->tool_emitted) {
        return;
    }
    p->tool_emitted = true;
    if (p->tool_cb == NULL) {
        return;
    }
    for (size_t i = 0; i < LLM_SSE_TOOL_MAX; i++) {
        if (p->tools[i].name[0] == '\0') {
            continue;
        }
        p->tool_cb(&p->tools[i], p->tool_ctx);
    }
}

/** 处理一行完整的 SSE 数据行。 */
static void handle_line(llm_sse_t *p, const char *line)
{
    if (line[0] == '\0') {
        return;
    }

    const char *payload = line;
    if (strncmp(line, "data:", 5) == 0) {
        payload = line + 5;
        while (*payload == ' ') {
            payload++;
        }
        if (*payload == '\0') {
            return;
        }
        if (strcmp(payload, "[DONE]") == 0) {
            p->done = true;
            emit_tools(p);
            return;
        }
    } else if (line[0] == ':' || strncmp(line, "event:", 6) == 0 ||
               strncmp(line, "id:", 3) == 0 || strncmp(line, "retry:", 6) == 0) {
        /* SSE 的其它字段行，忽略 */
        return;
    }
    /* 注意：不是 "data:" 开头不代表可以忽略 ——
       参数非法时服务端直接吐裸 JSON（没有 data: 前缀），
       那种情况必须照样把错误抓出来，否则页面只会显示「空回复」。 */

    cJSON *json = cJSON_Parse(payload);
    if (json == NULL) {
        return;
    }

    /* 错误也走同一个信封 */
    cJSON *base = cJSON_GetObjectItem(json, "base_resp");
    if (base != NULL) {
        cJSON *code = cJSON_GetObjectItem(base, "status_code");
        if (cJSON_IsNumber(code)) {
            p->status_code = (long)code->valuedouble;
        }
        cJSON *msg = cJSON_GetObjectItem(base, "status_msg");
        if (cJSON_IsString(msg) && msg->valuestring != NULL && msg->valuestring[0] != '\0') {
            /* status_code = 0 且文案是 success 之类，表示这一块是正常的 */
            bool benign = (p->status_code == 0) &&
                          (strcmp(msg->valuestring, "success") == 0 ||
                           strcmp(msg->valuestring, "ok") == 0);
            if (!benign && p->err[0] == '\0') {
                snprintf(p->err, sizeof(p->err), "%s", msg->valuestring);
            }
        }
    }
    cJSON *err_obj = cJSON_GetObjectItem(json, "error");
    if (err_obj != NULL) {
        cJSON *msg = cJSON_GetObjectItem(err_obj, "message");
        if (cJSON_IsString(msg) && msg->valuestring != NULL && p->err[0] == '\0') {
            snprintf(p->err, sizeof(p->err), "%s", msg->valuestring);
        }
    }

    /* choices 是**数组**（[{"index":0,"delta":{...}}]），不是对象 ——
       用 cJSON_GetObjectItem 取数组里的 key 是取不到的。 */
    cJSON *choices = cJSON_GetObjectItem(json, "choices");
    cJSON *choice = NULL;
    if (choices != NULL) {
        if (cJSON_IsArray(choices)) {
            choice = cJSON_GetArrayItem(choices, 0);
        } else if (cJSON_IsObject(choices)) {
            choice = choices;
        }
    }
    if (choice != NULL) {
        cJSON *delta = cJSON_GetObjectItem(choice, "delta");
        cJSON *msg = cJSON_GetObjectItem(choice, "message");

        /* 工具调用：流式时 function.arguments 是一片片来的，逐块累积。
           非流式形态（整块 tool_calls 放在 message 里）也认。 */
        cJSON *tcs = delta != NULL ? cJSON_GetObjectItem(delta, "tool_calls") : NULL;
        if (!cJSON_IsArray(tcs) && msg != NULL) {
            tcs = cJSON_GetObjectItem(msg, "tool_calls");
        }
        if (cJSON_IsArray(tcs)) {
            /* 调试：把分片原文交出去。MiniMax 的流式格式和 OpenAI 的
               不完全一样，看不清原文就没法正确解析。
               只回调前 20 次 —— 模型有时会陷入「同一个工具反复生成」的循环，
               不限次数能把串口刷爆。 */
            if (p->tool_raw_cb != NULL && p->tool_raw_count < 20) {
                char *raw = cJSON_PrintUnformatted(tcs);
                if (raw != NULL) {
                    p->tool_raw_count++;
                    p->tool_raw_cb(raw, p->tool_raw_ctx);
                    cJSON_free(raw);
                }
            }
            cJSON *tc = NULL;
            cJSON_ArrayForEach(tc, tcs) {
                accumulate_tool(p, tc);
            }
        }

        /* 增量正文在 delta.content；
           原生 v2 接口流式的**最后一块**带的是完整消息（message.content）——
           那是全文，不能追加（会把已收到的正文再拼一遍），
           只在全程没收到过增量时用它兜底。 */
        cJSON *content = delta != NULL ? cJSON_GetObjectItem(delta, "content") : NULL;
        if (cJSON_IsString(content) && content->valuestring != NULL &&
            content->valuestring[0] != '\0') {
            p->got_delta = true;
        } else if (p->got_delta) {
            content = NULL;
        } else {
            content = msg != NULL ? cJSON_GetObjectItem(msg, "content") : NULL;
        }
        if (cJSON_IsString(content) && content->valuestring != NULL &&
            content->valuestring[0] != '\0') {
            if (p->cb != NULL) {
                p->cb(content->valuestring, strlen(content->valuestring), p->ctx);
            }
        }
    }
    cJSON_Delete(json);
}

void llm_sse_feed(llm_sse_t *p, const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == '\n') {
            p->line[p->line_len] = '\0';
            handle_line(p, p->line);
            p->line_len = 0;
            continue;
        }
        if (c == '\r') {
            continue;
        }
        /* 行太长就丢掉后面的部分，避免缓冲越界 */
        if (p->line_len + 1 < sizeof(p->line)) {
            p->line[p->line_len++] = c;
        }
    }
}

long llm_sse_error_code(const char *body)
{
    cJSON *json = cJSON_Parse(body);
    if (json == NULL) {
        return 0;
    }
    long code = 0;
    cJSON *base = cJSON_GetObjectItem(json, "base_resp");
    if (base != NULL) {
        cJSON *c = cJSON_GetObjectItem(base, "status_code");
        if (cJSON_IsNumber(c)) {
            code = (long)c->valuedouble;
        }
    }
    if (code == 0) {
        cJSON *err = cJSON_GetObjectItem(json, "error");
        if (err != NULL) {
            cJSON *c = cJSON_GetObjectItem(err, "code");
            if (cJSON_IsNumber(c)) {
                code = (long)c->valuedouble;
            }
        }
    }
    cJSON_Delete(json);
    return code;
}

void llm_sse_finish(llm_sse_t *p)
{
    if (p == NULL) {
        return;
    }
    if (p->line_len > 0) {
        /* 缓冲里还有半行：服务端没给结尾换行（错误体常见），
           不处理的话这一行就丢了。 */
        p->line[p->line_len] = '\0';
        handle_line(p, p->line);
        p->line_len = 0;
    }
    /* 服务端可能没发 [DONE]（连接断了）—— 收尾时把攒好的工具调用交出去 */
    emit_tools(p);
}

void llm_sse_extract_error(const char *body, char *out, size_t out_len)
{
    cJSON *json = cJSON_Parse(body);
    if (json == NULL) {
        snprintf(out, out_len, "%s", body);
        return;
    }

    const char *msg = NULL;
    cJSON *err = cJSON_GetObjectItem(json, "error");
    if (err != NULL) {
        cJSON *m = cJSON_GetObjectItem(err, "message");
        if (cJSON_IsString(m)) {
            msg = m->valuestring;
        }
    }
    if (msg == NULL) {
        cJSON *base = cJSON_GetObjectItem(json, "base_resp");
        if (base != NULL) {
            cJSON *m = cJSON_GetObjectItem(base, "status_msg");
            if (cJSON_IsString(m)) {
                msg = m->valuestring;
            }
        }
    }
    snprintf(out, out_len, "%s", msg != NULL ? msg : body);
    cJSON_Delete(json);
}
