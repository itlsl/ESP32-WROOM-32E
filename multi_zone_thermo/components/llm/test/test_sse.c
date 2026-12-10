/**
 * @file test_sse.c
 * @brief llm_sse 的主机端单元测试。
 *
 * 为什么要它：设备上没有余额时，MiniMax 的正向流式正文没法真跑一遍，
 * 而 SSE 解析恰恰是最容易出错的一环（行切分、字段路径、末尾整块不重复）。
 * 这里用**真实的 SSE 字节流**在主机上验证同一份解析代码。
 *
 * 编译运行见同目录的 run_host_test.sh。
 */
#include <stdio.h>
#include <string.h>

#include "llm_sse.h"

static int g_failures;

#define CHECK(cond, fmt, ...)                                      \
    do {                                                           \
        if (!(cond)) {                                             \
            printf("  ✗ " fmt "\n", ##__VA_ARGS__);               \
            g_failures++;                                          \
        }                                                          \
    } while (0)

/** 累积回调收到��的所有增量正文。 */
static void on_delta(const char *text, size_t len, void *ctx)
{
    char *buf = (char *)ctx;
    size_t used = strlen(buf);
    if (used + len + 1 < 4096) {
        memcpy(buf + used, text, len);
        buf[used + len] = '\0';
    }
}

/** 把一段数据切成小块喂进去，逼出「一行被拆到两个 chunk」的边界问题。 */
static void feed_in_chunks(llm_sse_t *p, const char *data, size_t len, size_t chunk)
{
    for (size_t i = 0; i < len; i += chunk) {
        size_t n = (len - i < chunk) ? (len - i) : chunk;
        llm_sse_feed(p, data + i, n);
    }
}

/** 真实形态的流式响应（MiniMax 原生 v2，文档里的结构）。 */
static const char *STREAM_OK =
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"现在设备\",\"role\":\"assistant\"}}],"
    "\"created\":0,\"model\":\"MiniMax-M3.1-Flash\",\"object\":\"chat.completion.chunk\"}\n\n"
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"温度是 21.3℃\",\"role\":\"assistant\"}}],"
    "\"created\":0,\"model\":\"MiniMax-M3.1-Flash\",\"object\":\"chat.completion.chunk\"}\n\n"
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"finish_reason\":\"stop\",\"message\":{\"content\":\"现在设备温度是 21.3℃\",\"role\":\"assistant\"}}],"
    "\"created\":0,\"model\":\"MiniMax-M3.1-Flash\",\"object\":\"chat.completion\",\"usage\":{\"total_tokens\":42},"
    "\"base_resp\":{\"status_code\":0,\"status_msg\":\"\"}}\n\n"
    "data: [DONE]\n\n";

/** 余额不足时的流（HTTP 200，但信封里带错误）。 */
static const char *STREAM_BALANCE =
    "data: {\"id\":\"x\",\"choices\":null,\"created\":0,\"model\":\"MiniMax-M3.1-Flash\",\"object\":\"chat.completion\","
    "\"usage\":null,\"base_resp\":{\"status_code\":1008,\"status_msg\":\"insufficient balance\"}}\n\n"
    "data: [DONE]\n\n";

static void test_stream_ok(void)
{
    printf("正向流：增量正文能正确拼起来\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    /* 故意用 7 字节的小块喂，逼出行被拆开的边界 */
    feed_in_chunks(&p, STREAM_OK, strlen(STREAM_OK), 7);

    CHECK(p.done, "应该识别出 data: [DONE]");
    CHECK(p.err[0] == '\0', "不该有错误，实际: %s", p.err);
    /* 末尾那块是「全文」，不能追加 —— 否则正文会变成两遍 */
    CHECK(strcmp(buf, "现在设备温度是 21.3℃") == 0,
          "拼出来的正文不对，实际: 「%s」", buf);
}

static void test_stream_balance_error(void)
{
    printf("错误流：base_resp 里的错误能被抓出来\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    feed_in_chunks(&p, STREAM_BALANCE, strlen(STREAM_BALANCE), 5);

    CHECK(strcmp(p.err, "insufficient balance") == 0,
          "错误信息不对，实际: 「%s」", p.err);
    CHECK(p.done, "应该识别出 data: [DONE]");
    CHECK(buf[0] == '\0', "错误流不该有正文");
}

/** 参数非法时服务端直接吐裸 JSON（没有 "data: " 前缀）—— 实测形态。 */
static const char *BARE_JSON_ERROR =
    "{\"choices\":null,\"usage\":null,\"base_resp\":{\"status_code\":2013,"
    "\"status_msg\":\"invalid params, code: 2013, msg: invalid params, unknown model ''\"}}\n";

/** 正常块里 base_resp 是成功的形态，不能当成错误。 */
static const char *STREAM_OK_WITH_BASE_RESP =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"在的\"}}],"
    "\"base_resp\":{\"status_code\":0,\"status_msg\":\"success\"}}\n\n"
    "data: [DONE]\n\n";

static void test_bare_json_error(void)
{
    printf("裸 JSON 错误体（没有 data: 前缀）也能被抓出来\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    llm_sse_feed(&p, BARE_JSON_ERROR, strlen(BARE_JSON_ERROR));

    CHECK(p.status_code == 2013, "应该抓到状态码 2013，实际: %ld", p.status_code);
    CHECK(strstr(p.err, "invalid params") != NULL,
          "错误信息不对，实际: 「%s」", p.err);
    CHECK(buf[0] == '\0', "错误体不该有正文");
}

static void test_success_base_resp_not_error(void)
{
    printf("base_resp 里的 success 不算错误\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    llm_sse_feed(&p, STREAM_OK_WITH_BASE_RESP, strlen(STREAM_OK_WITH_BASE_RESP));

    CHECK(p.err[0] == '\0', "不该有错误，实际: 「%s」", p.err);
    CHECK(p.status_code == 0, "状态码应该是 0，实际: %ld", p.status_code);
    CHECK(strcmp(buf, "在的") == 0, "正文不对，实际: 「%s」", buf);
}

static void test_error_code(void)
{
    printf("错误体里的状态码能取出来\n");
    CHECK(llm_sse_error_code("{\"base_resp\":{\"status_code\":1008,\"status_msg\":\"insufficient balance\"}}") == 1008,
          "原生形态取码不对");
    CHECK(llm_sse_error_code("{\"error\":{\"message\":\"insufficient balance (1008)\"}}") == 0,
          "OpenAI 形态没有 base_resp，应返回 0");
    CHECK(llm_sse_error_code("这不是 JSON") == 0, "非 JSON 应返回 0");
}

/** 鉴权失败时服务端的真实响应：HTTP 200 + 裸 JSON，**没有结尾换行**。 */
static const char *BARE_JSON_NO_NEWLINE =
    "{\"base_resp\":{\"status_code\":1004,"
    "\"status_msg\":\"login fail: Please carry the API secret key\"}}";

static void test_no_trailing_newline(void)
{
    printf("最后一行没有换行符也不能丢\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init(&p, on_delta, buf);

    llm_sse_feed(&p, BARE_JSON_NO_NEWLINE, strlen(BARE_JSON_NO_NEWLINE));
    /* 还没收尾时这一行还在缓冲里 */
    CHECK(p.err[0] == '\0', "收尾前不该有错误，实际: 「%s」", p.err);

    llm_sse_finish(&p);
    CHECK(p.status_code == 1004, "应该抓到状态码 1004，实际: %ld", p.status_code);
    CHECK(strstr(p.err, "login fail") != NULL,
          "错误信息不该丢，实际: 「%s」", p.err);
}

static void test_extract_error(void)
{
    printf("错误体翻译：两种形态都能挑出人话\n");
    char out[256];

    llm_sse_extract_error(
        "{\"type\":\"error\",\"error\":{\"type\":\"insufficient_balance_error\","
        "\"message\":\"insufficient balance (1008)\",\"http_code\":\"402\"}}",
        out, sizeof(out));
    CHECK(strcmp(out, "insufficient balance (1008)") == 0,
          "OpenAI 形态翻译不对: 「%s」", out);

    llm_sse_extract_error(
        "{\"base_resp\":{\"status_code\":1008,\"status_msg\":\"insufficient balance\"}}",
        out, sizeof(out));
    CHECK(strcmp(out, "insufficient balance") == 0,
          "原生形态翻译不对: 「%s」", out);

    llm_sse_extract_error("这不是 JSON", out, sizeof(out));
    CHECK(strcmp(out, "这不是 JSON") == 0,
          "非 JSON 应原样返回，实际: 「%s」", out);
}

/* ---------------------------------------------------------------- 工具调用 */

static llm_tool_t g_tool;
static int g_tool_calls;

static void on_tool(const llm_tool_t *tool, void *ctx)
{
    (void)ctx;
    g_tool = *tool;
    g_tool_calls++;
}

/** 流式工具调用的真实形态：arguments 一片一片来，id 和 name 只在第一片。 */
static const char *STREAM_TOOL =
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"id\":\"call_abc\",\"type\":\"function\","
    "\"function\":{\"name\":\"set_relay\",\"arguments\":\"\"}}]}}]}\n\n"
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"function\":{\"arguments\":\"{\\\"channel\\\":\"}}]}}]}\n\n"
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"function\":{\"arguments\":\"1,\\\"on\\\":true}\"}}]}}]}\n\n"
    "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"finish_reason\":\"tool_calls\"}]}\n\n"
    "data: [DONE]\n\n";

static void test_stream_tool_call(void)
{
    printf("流式工具调用：arguments 分片能正确拼起来\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init_tools(&p, on_delta, buf, on_tool, NULL);

    g_tool_calls = 0;
    memset(&g_tool, 0, sizeof(g_tool));

    feed_in_chunks(&p, STREAM_TOOL, strlen(STREAM_TOOL), 9);

    CHECK(g_tool_calls == 1, "应该回调 1 次工具，实际 %d 次", g_tool_calls);
    CHECK(strcmp(g_tool.name, "set_relay") == 0,
          "工具名不对，实际「%s」", g_tool.name);
    CHECK(strcmp(g_tool.args, "{\"channel\":1,\"on\":true}") == 0,
          "参数拼错了，实际「%s」", g_tool.args);
    CHECK(strcmp(g_tool.id, "call_abc") == 0,
          "调用 id 不对，实际「%s」", g_tool.id);
    CHECK(!g_tool.overflow, "不该标记溢出");
    CHECK(buf[0] == '\0', "只调工具那轮不该有正文");
    CHECK(p.tool_count == 1, "统计的工具数不对，实际 %zu", p.tool_count);
}

/** name 被拆成两片（"set_" + "relay"）时应该拼成完整的。 */
static const char *STREAM_TOOL_NAME_SPLIT =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"id\":\"c1\",\"function\":{\"name\":\"set_\",\"arguments\":\"\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"function\":{\"name\":\"relay\",\"arguments\":\"{}\"}}]}}]}\n\n"
    "data: [DONE]\n\n";

static void test_tool_name_split(void)
{
    printf("工具名被拆片时能拼完整\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init_tools(&p, on_delta, buf, on_tool, NULL);

    g_tool_calls = 0;
    memset(&g_tool, 0, sizeof(g_tool));

    llm_sse_feed(&p, STREAM_TOOL_NAME_SPLIT, strlen(STREAM_TOOL_NAME_SPLIT));

    CHECK(g_tool_calls == 1, "应该回调 1 次工具，实际 %d 次", g_tool_calls);
    CHECK(strcmp(g_tool.name, "set_relay") == 0,
          "工具名拼错了，实际「%s」", g_tool.name);
    CHECK(p.tool_count == 1, "同一个工具不该算成两个，实际 %zu", p.tool_count);
}

/** 非流式形态：整块 tool_calls 放在 message 里。 */
static const char *STREAM_TOOL_IN_MESSAGE =
    "data: {\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
    "\"tool_calls\":[{\"index\":0,\"id\":\"call_x\",\"type\":\"function\","
    "\"function\":{\"name\":\"set_backlight\",\"arguments\":\"{\\\"duty\\\":60}\"}}]}}]}\n\n"
    "data: [DONE]\n\n";

static void test_tool_in_message(void)
{
    printf("非流式形态（message 里带 tool_calls）也能认\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init_tools(&p, on_delta, buf, on_tool, NULL);

    g_tool_calls = 0;
    memset(&g_tool, 0, sizeof(g_tool));

    llm_sse_feed(&p, STREAM_TOOL_IN_MESSAGE, strlen(STREAM_TOOL_IN_MESSAGE));

    CHECK(g_tool_calls == 1, "应该回调 1 次工具，实际 %d 次", g_tool_calls);
    CHECK(strcmp(g_tool.name, "set_backlight") == 0,
          "工具名不对，实际「%s」", g_tool.name);
    CHECK(strcmp(g_tool.args, "{\"duty\":60}") == 0,
          "参数不对，实际「%s」", g_tool.args);
}

/** 参数太长必须被截断并标记 —— 模型输出不可信，不能让它撑爆缓冲。 */
static void test_tool_args_overflow(void)
{
    printf("超长参数被截断并标记溢出\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init_tools(&p, on_delta, buf, on_tool, NULL);

    g_tool_calls = 0;
    memset(&g_tool, 0, sizeof(g_tool));

    char big[600];
    memset(big, 'x', sizeof(big));
    big[sizeof(big) - 1] = '\0';

    char line[1200];
    snprintf(line, sizeof(line),
             "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
             "\"id\":\"c1\",\"function\":{\"name\":\"t\",\"arguments\":\"%s\"}}]}}]}\n\n",
             big);
    llm_sse_feed(&p, line, strlen(line));
    llm_sse_finish(&p);

    CHECK(g_tool_calls == 1, "应该回调 1 次工具，实际 %d 次", g_tool_calls);
    CHECK(g_tool.overflow, "超长参数必须标记溢出");
    CHECK(strlen(g_tool.args) == LLM_SSE_TOOL_ARGS_MAX - 1,
          "参数应该被截到上限，实际长度 %zu", strlen(g_tool.args));
    CHECK(p.tool_overflow, "解析器上也要记着溢出了");
}

/**
 * MiniMax 的真实形态：同一个工具调用发**三条**分片 ——
 * 先一条 arguments 为空的、再一条只有 arguments 的、最后整条再来一遍。
 *
 * 这是从设备上抓到的原文（见 llm.c 的 on_tool_raw）。
 * 之前的实现是无脑累加，结果三个分片拼成「{}{}」——
 * 参数成了残缺的 JSON，工具调用直接被拒。
 */
static const char *STREAM_TOOL_MINIMAX =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"id\":\"call_x\",\"type\":\"function\","
    "\"function\":{\"name\":\"set_relay\",\"arguments\":\"\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"function\":{\"arguments\":\"{\\\"channel\\\":1,\\\"on\\\":true}\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"id\":\"call_x\",\"type\":\"function\","
    "\"function\":{\"name\":\"set_relay\","
    "\"arguments\":\"{\\\"channel\\\":1,\\\"on\\\":true}\"}}]}}]}\n\n"
    "data: [DONE]\n\n";


/**
 * OpenAI 兼容端点的形态：arguments 是**真增量**，每一片单独看都不是完整 JSON。
 * 旧实现只认 MiniMax 的三段式，结果每一片都把前面攒的覆盖掉，
 * 最后只剩最后一片（一个 "}"），参数直接报废。
 */
static const char *STREAM_TOOL_OPENAI_INCR =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_z\",\"type\":\"function\",\"function\":{\"name\":\"create_task\",\"arguments\":\"{\\\"kind\\\":\\\"timer\\\",\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"title\\\":\\\"x\\\",\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"act\\\":\\\"relay\\\"}\"}}]}}]}\n\n"
    "data: [DONE]\n\n";

/**
 * 分片正好是合法 JSON 标量（"1"）的陷阱 —— 标题「1分钟后关灯」里的 1
 * 恰好被切成独立一片。「这一片自己能不能解析」不能用来判「是不是完整的一份」。
 */
static const char *STREAM_TOOL_SCALAR_FRAG =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_z\",\"type\":\"function\",\"function\":{\"name\":\"create_task\",\"arguments\":\"{\\\"kind\\\":\\\"timer\\\",\\\"title\\\":\\\"\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"1\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"分钟\\\",\\\"act\\\":\\\"relay\\\"}\"}}]}}]}\n\n"
    "data: [DONE]\n\n";

static void test_openai_incremental_fragments(void)
{
    printf("OpenAI 兼容端点的真增量分片：参数要拼得完整\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init_tools(&p, on_delta, buf, on_tool, NULL);

    g_tool_calls = 0;
    memset(&g_tool, 0, sizeof(g_tool));

    llm_sse_feed(&p, STREAM_TOOL_OPENAI_INCR, strlen(STREAM_TOOL_OPENAI_INCR));

    CHECK(g_tool_calls == 1, "应该回调 1 次工具，实际 %d 次", g_tool_calls);
    CHECK(strcmp(g_tool.args, "{\"kind\":\"timer\",\"title\":\"x\",\"act\":\"relay\"}") == 0,
          "参数拼错了，实际「%s」", g_tool.args);
    CHECK(strcmp(g_tool.name, "create_task") == 0,
          "工具名不对，实际「%s」", g_tool.name);
}

static void test_scalar_fragment_not_overwrite(void)
{
    printf("分片恰好是合法 JSON 标量时不能覆盖前面攒的\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init_tools(&p, on_delta, buf, on_tool, NULL);

    g_tool_calls = 0;
    memset(&g_tool, 0, sizeof(g_tool));

    llm_sse_feed(&p, STREAM_TOOL_SCALAR_FRAG, strlen(STREAM_TOOL_SCALAR_FRAG));

    CHECK(g_tool_calls == 1, "应该回调 1 次工具，实际 %d 次", g_tool_calls);
    CHECK(strcmp(g_tool.args, "{\"kind\":\"timer\",\"title\":\"1分钟\",\"act\":\"relay\"}") == 0,
          "参数拼错了，实际「%s」", g_tool.args);
}

static void test_minimax_three_fragments(void)
{
    printf("MiniMax 的三段式分片：参数不能拼成 {}{}\n");
    char buf[4096] = "";
    llm_sse_t p;
    llm_sse_init_tools(&p, on_delta, buf, on_tool, NULL);

    g_tool_calls = 0;
    memset(&g_tool, 0, sizeof(g_tool));

    llm_sse_feed(&p, STREAM_TOOL_MINIMAX, strlen(STREAM_TOOL_MINIMAX));

    CHECK(g_tool_calls == 1, "应该回调 1 次工具，实际 %d 次", g_tool_calls);
    CHECK(strcmp(g_tool.args, "{\"channel\":1,\"on\":true}") == 0,
          "参数拼错了，实际「%s」", g_tool.args);
    CHECK(strcmp(g_tool.name, "set_relay") == 0,
          "工具名不对，实际「%s」", g_tool.name);
    CHECK(strcmp(g_tool.id, "call_x") == 0, "调用 id 不对，实际「%s」", g_tool.id);
    CHECK(p.tool_count == 1, "三条分片只能算 1 个调用，实际 %zu", p.tool_count);
}

int main(void)
{
    printf("== llm_sse 主机端单元测试 ==\n");
    test_stream_ok();
    test_stream_balance_error();
    test_bare_json_error();
    test_no_trailing_newline();
    test_success_base_resp_not_error();
    test_error_code();
    test_extract_error();
    test_stream_tool_call();
    test_tool_name_split();
    test_tool_in_message();
    test_tool_args_overflow();
    test_minimax_three_fragments();
    test_openai_incremental_fragments();
    test_scalar_fragment_not_overwrite();

    if (g_failures == 0) {
        printf("全部通过\n");
        return 0;
    }
    printf("失败 %d 项\n", g_failures);
    return 1;
}
