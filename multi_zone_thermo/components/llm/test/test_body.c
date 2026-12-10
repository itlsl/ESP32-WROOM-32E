/**
 * 请求体组装的主机端单元测试。
 *
 * 手拼 JSON 最容易出的错是「少一个逗号」「引号没转义」「长度算错」——
 * 在设备上这些错都表现为「模型服务没回话」或者「请求体组装失败」，
 * 极难查。这里在主机上把组出来的请求体用 cJSON 解一遍，逐项核对。
 *
 * 用法：components/llm/test/run_host_test.sh
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "llm_body.h"

static int g_failed;

#define CHECK(cond, fmt, ...)                       \
    do {                                             \
        if (!(cond)) {                               \
            printf("  ✗ " fmt "\n", ##__VA_ARGS__); \
            g_failed++;                              \
        }                                            \
    } while (0)

/* ---------------------------------------------------------------- 用例 */

/** 基本结构：model / max_completion_tokens / stream / messages。 */
static void test_basic(void)
{
    printf("基本结构\n");
    llm_message_t msgs[2] = {
        {"system", "你是助手"},
        {"user", "打开继电器"},
    };
    size_t len = 0;
    const char *err = NULL;
    char *body = llm_body_build("MiniMax-M3", 2048, msgs, 2, NULL, 0, NULL, 0, &len, &err);
    CHECK(body != NULL, "组装失败：%s", err != NULL ? err : "?");
    if (body == NULL) {
        return;
    }
    CHECK(len == strlen(body), "长度对不上：报的 %zu，实际 %zu", len, strlen(body));

    cJSON *root = cJSON_Parse(body);
    CHECK(root != NULL, "不是合法 JSON");
    if (root == NULL) {
        free(body);
        return;
    }

    cJSON *model = cJSON_GetObjectItem(root, "model");
    CHECK(cJSON_IsString(model) && strcmp(model->valuestring, "MiniMax-M3") == 0,
          "model 不对");
    cJSON *mt = cJSON_GetObjectItem(root, "max_completion_tokens");
    CHECK(cJSON_IsNumber(mt) && mt->valueint == 2048, "max_completion_tokens 不对");
    cJSON *stream = cJSON_GetObjectItem(root, "stream");
    CHECK(cJSON_IsBool(stream) && stream->valueint == 1, "stream 不对");

    cJSON *arr = cJSON_GetObjectItem(root, "messages");
    CHECK(cJSON_IsArray(arr), "messages 不是数组");
    if (cJSON_IsArray(arr)) {
        CHECK(cJSON_GetArraySize(arr) == 2, "消息条数不对：%d", cJSON_GetArraySize(arr));
        cJSON *m0 = cJSON_GetArrayItem(arr, 0);
        cJSON *m1 = cJSON_GetArrayItem(arr, 1);
        CHECK(strcmp(cJSON_GetObjectItem(m0, "role")->valuestring, "system") == 0,
              "第 1 条的 role 不对");
        CHECK(strcmp(cJSON_GetObjectItem(m0, "content")->valuestring, "你是助手") == 0,
              "第 1 条的内容不对");
        CHECK(strcmp(cJSON_GetObjectItem(m1, "role")->valuestring, "user") == 0,
              "第 2 条的 role 不对");
        CHECK(strcmp(cJSON_GetObjectItem(m1, "content")->valuestring, "打开继电器") == 0,
              "第 2 条的内容不对");
    }

    cJSON_Delete(root);
    free(body);
}

/** 转义：引号、反斜杠、换行、制表符、控制字符、中文都得原样还原。 */
static void test_escape(void)
{
    printf("字符串转义\n");
    const char *tricky = "他说\"你好\"\n第二行\t制表\\反斜杠\x01 结束";
    llm_message_t msgs[1] = {{"user", tricky}};
    size_t len = 0;
    const char *err = NULL;
    char *body = llm_body_build("m", 100, msgs, 1, NULL, 0, NULL, 0, &len, &err);
    CHECK(body != NULL, "组装失败：%s", err != NULL ? err : "?");
    if (body == NULL) {
        return;
    }
    CHECK(len == strlen(body), "长度对不上：报的 %zu，实际 %zu", len, strlen(body));

    cJSON *root = cJSON_Parse(body);
    CHECK(root != NULL, "不是合法 JSON");
    if (root != NULL) {
        cJSON *arr = cJSON_GetObjectItem(root, "messages");
        cJSON *m0 = cJSON_GetArrayItem(arr, 0);
        const char *back = cJSON_GetObjectItem(m0, "content")->valuestring;
        CHECK(strcmp(back, tricky) == 0, "内容转义后还原不了：%s", back);
        cJSON_Delete(root);
    }
    free(body);
}

/** 工具定义：名字、说明、schema 都要原样送到模型面前。 */
static void test_tools(void)
{
    printf("工具定义\n");
    llm_message_t msgs[1] = {{"user", "开灯"}};
    llm_tool_def_t tools[1] = {
        {"set_relay", "开关继电器", "{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\"}}}"},
    };
    size_t len = 0;
    const char *err = NULL;
    char *body = llm_body_build("m", 100, msgs, 1, tools, 1, NULL, 0, &len, &err);
    CHECK(body != NULL, "组装失败：%s", err != NULL ? err : "?");
    if (body == NULL) {
        return;
    }

    cJSON *root = cJSON_Parse(body);
    CHECK(root != NULL, "不是合法 JSON");
    if (root != NULL) {
        cJSON *ta = cJSON_GetObjectItem(root, "tools");
        CHECK(cJSON_IsArray(ta) && cJSON_GetArraySize(ta) == 1, "tools 数组不对");
        if (cJSON_IsArray(ta) && cJSON_GetArraySize(ta) == 1) {
            cJSON *t0 = cJSON_GetArrayItem(ta, 0);
            CHECK(strcmp(cJSON_GetObjectItem(t0, "type")->valuestring, "function") == 0,
                  "type 不对");
            cJSON *fn = cJSON_GetObjectItem(t0, "function");
            CHECK(strcmp(cJSON_GetObjectItem(fn, "name")->valuestring, "set_relay") == 0,
                  "工具名不对");
            CHECK(strcmp(cJSON_GetObjectItem(fn, "description")->valuestring, "开关继电器") == 0,
                  "工具说明不对");
            cJSON *params = cJSON_GetObjectItem(fn, "parameters");
            CHECK(cJSON_IsObject(params), "schema 不是对象");
        }
        cJSON_Delete(root);
    }
    free(body);
}

/** 工具结果回填：assistant(tool_calls) + tool(结果) 一对。 */
static void test_tool_results(void)
{
    printf("工具结果回填\n");
    llm_message_t msgs[1] = {{"user", "打开继电器"}};
    llm_tool_result_t results[1] = {
        {"call_1", "set_relay", "{\"on\":true}", "继电器全部已吸合（通电）"},
    };
    size_t len = 0;
    const char *err = NULL;
    char *body = llm_body_build("m", 100, msgs, 1, NULL, 0, results, 1, &len, &err);
    CHECK(body != NULL, "组装失败：%s", err != NULL ? err : "?");
    if (body == NULL) {
        return;
    }

    cJSON *root = cJSON_Parse(body);
    CHECK(root != NULL, "不是合法 JSON");
    if (root != NULL) {
        cJSON *arr = cJSON_GetObjectItem(root, "messages");
        CHECK(cJSON_GetArraySize(arr) == 3, "消息条数不对：%d", cJSON_GetArraySize(arr));

        cJSON *asst = cJSON_GetArrayItem(arr, 1);
        CHECK(strcmp(cJSON_GetObjectItem(asst, "role")->valuestring, "assistant") == 0,
              "第 2 条不是 assistant");
        cJSON *calls = cJSON_GetObjectItem(asst, "tool_calls");
        CHECK(cJSON_IsArray(calls) && cJSON_GetArraySize(calls) == 1, "tool_calls 不对");
        if (cJSON_IsArray(calls) && cJSON_GetArraySize(calls) == 1) {
            cJSON *c0 = cJSON_GetArrayItem(calls, 0);
            CHECK(strcmp(cJSON_GetObjectItem(c0, "id")->valuestring, "call_1") == 0,
                  "tool_call 的 id 不对");
            CHECK(strcmp(cJSON_GetObjectItem(c0, "type")->valuestring, "function") == 0,
                  "tool_call 的 type 不对");
            cJSON *fn = cJSON_GetObjectItem(c0, "function");
            CHECK(strcmp(cJSON_GetObjectItem(fn, "name")->valuestring, "set_relay") == 0,
                  "tool_call 的名字不对");
            CHECK(strcmp(cJSON_GetObjectItem(fn, "arguments")->valuestring, "{\"on\":true}") == 0,
                  "tool_call 的参数没原样回显");
        }

        cJSON *tm = cJSON_GetArrayItem(arr, 2);
        CHECK(strcmp(cJSON_GetObjectItem(tm, "role")->valuestring, "tool") == 0,
              "第 3 条不是 tool");
        CHECK(strcmp(cJSON_GetObjectItem(tm, "tool_call_id")->valuestring, "call_1") == 0,
              "tool_call_id 不对");
        CHECK(strcmp(cJSON_GetObjectItem(tm, "content")->valuestring, "继电器全部已吸合（通电）") == 0,
              "工具结果内容不对");
        cJSON_Delete(root);
    }
    free(body);
}

/** 边界：太大了要报错，别发出去。 */
static void test_limits(void)
{
    printf("边界\n");
    llm_message_t msgs[1] = {{"user", "短"}};
    size_t len = 0;
    const char *err = NULL;

    /* 没消息 */
    char *body = llm_body_build("m", 100, msgs, 0, NULL, 0, NULL, 0, &len, &err);
    CHECK(body == NULL, "没有消息时不该组出请求体");
    CHECK(err != NULL, "失败时该说明原因");

    /* 超大 */
    char *big = malloc(LLM_BODY_MAX + 64);
    CHECK(big != NULL, "内存不够");
    if (big != NULL) {
        memset(big, 'x', LLM_BODY_MAX + 32);
        big[LLM_BODY_MAX + 32] = '\0';
        llm_message_t bigmsgs[1] = {{"user", big}};
        err = NULL;
        body = llm_body_build("m", 100, bigmsgs, 1, NULL, 0, NULL, 0, &len, &err);
        CHECK(body == NULL, "超上限时不该组出请求体");
        CHECK(err != NULL, "超上限时该说明原因");
        free(big);
    }
}

/** 内容刚好压着上限：边界上不能误报。 */
static void test_just_under_limit(void)
{
    printf("压着上限\n");
    /* 组一条刚刚好不超过 LLM_BODY_MAX 的请求 */
    size_t overhead = 0;
    llm_message_t probe[1] = {{"user", ""}};
    size_t len = 0;
    const char *err = NULL;
    char *body = llm_body_build("m", 100, probe, 1, NULL, 0, NULL, 0, &len, &err);
    CHECK(body != NULL, "空内容也该组得出来");
    if (body != NULL) {
        overhead = len;
        free(body);
    }

    char *text = malloc(LLM_BODY_MAX - overhead);
    CHECK(text != NULL, "内存不够");
    if (text == NULL) {
        return;
    }
    memset(text, 'a', LLM_BODY_MAX - overhead - 1);
    text[LLM_BODY_MAX - overhead - 1] = '\0';
    llm_message_t msgs[1] = {{"user", text}};
    err = NULL;
    body = llm_body_build("m", 100, msgs, 1, NULL, 0, NULL, 0, &len, &err);
    CHECK(body != NULL, "正好在上限内却组不出来：%s", err != NULL ? err : "?");
    if (body != NULL) {
        CHECK(len < LLM_BODY_MAX, "长度 %zu 越界了", len);
        free(body);
    }
    free(text);
}

int main(void)
{
    test_basic();
    test_escape();
    test_tools();
    test_tool_results();
    test_limits();
    test_just_under_limit();

    if (g_failed == 0) {
        printf("请求体组装：全部通过\n");
        return 0;
    }
    printf("请求体组装：%d 项失败\n", g_failed);
    return 1;
}
