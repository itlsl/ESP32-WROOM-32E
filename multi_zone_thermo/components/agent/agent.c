/**
 * @file agent.c
 * @brief 会话编排实现。
 *
 * 一轮问答的流程：
 *   1. 拼 system 提示（角色 + 硬规则 + 设备状态快照 + 定时表）
 *   2. messages = system + 历史 + 本次提问
 *   3. 第一轮带工具调模型；模型要调工具就执行
 *   4. 有工具结果 → 第二轮（不带工具，把结果回填）让模型总结
 *   5. 存历史，置 done
 *
 * 为什么第二轮不带工具：只读工具的结果必须让模型看到才能回答，
 * 而再给一次工具它可能又去查一遍，白白多一次 HTTPS（握手要十几 KB 连续堆）。
 *
 * 内存：所有缓冲都是静态的。这台设备没有 PSRAM，静态区每一字节都是从堆里抠出来的，
 * 所以尺寸都按「够用」定，不按「宽裕」定。
 */
#include "agent.h"

#include "tools.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "llm.h"
#include "taskmgr.h"

static const char *TAG = "agent";

/* ------------------------------------------------------------------ */
/* 尺寸                                                                */
/* ------------------------------------------------------------------ */

/** system 提示的缓冲。实测约 1.5KB，留足余量给以后加任务栏清单。 */
#define SYSTEM_MAX  6144

/** 一次工具执行结果的字节上限。 */
#define TOOL_RESULT_MAX  512

/** 会话任务的栈：llm_sse_t（4.6KB）就在栈上，不能小。 */
#define CHAT_TASK_STACK  14336
#define CHAT_TASK_PRIO   5

/** 一轮里最多执行几个工具（与 llm_sse 的上限一致）。 */
#define TOOL_CALL_MAX  LLM_SSE_TOOL_MAX

/* ------------------------------------------------------------------ */
/* 静态状态                                                            */
/* ------------------------------------------------------------------ */

static QueueHandle_t s_queue;          /* 长度 1：一次只排一个提问 */
static SemaphoreHandle_t s_lock;       /* 保护下面这些跨任务读写的缓冲 */

static char s_question[AGENT_QUESTION_MAX];
static char s_reply[AGENT_REPLY_MAX];
static size_t s_reply_len;
static bool s_active;
static bool s_done;
static bool s_error;

/* 任务通知：独立于对话，不进模型的历史。 */
static char s_notify[256];

/* 历史：角色 + 内容。滚动覆盖最老的一条。 */
static char s_hist_role[AGENT_HISTORY_MAX][12];
static char s_hist_text[AGENT_HISTORY_MAX][AGENT_HISTORY_ITEM_MAX];
static int s_hist_count;
static int s_hist_next;

/* 本轮模型请求的工具调用（on_tool 回调里攒起来）。 */
static llm_tool_t s_calls[TOOL_CALL_MAX];
static size_t s_call_count;

/* ------------------------------------------------------------------ */
/* system 提示                                                         */
/* ------------------------------------------------------------------ */

/**
 * system 提示的固定部分。
 *
 * 写清楚「不能做什么」比写清楚「能做什么」更重要：模型默认会想办法满足用户，
 * 不说清楚它就会编一个不存在的工具名出来。
 *
 * 不放任何外部可控的文本（SSID、用户输入）—— 那是提示注入的入口。
 */
static const char *SYSTEM_FIXED =
    "你是多温区温控设备的助手。设备有 6 个温室，编号 1~6，"
    "每个温室一路温度传感器和一个加热继电器，整机共用一个目标温度。\n"
    "\n"
    "【模式】0 自动 / 2 制冷 / 3 制热 / 4 通风 / 5 节能。"
    "本机只能加热，制冷与通风不加热。\n"
    "【回差】低于「目标温度 - 回差」才开始加热，加热到目标温度才停。\n"
    "\n"
    "【你能做什么】\n"
    "读：read_status（设备状态已经在下面给了，不用先查）。\n"
    "建任务（以后做）：create_task（定时/条件）、create_flow（多步流程）。\n"
    "改/删/暂停任务：modify_task、delete_task、set_task_paused、clear_tasks。\n"
    "「现在做」也要建任务：用户说「把 3 号关了」，建一条 delay_min=0 的定时任务。\n"
    "\n"
    "【你不能做什么】\n"
    "启用哪些温室、目标温度上限、WiFi 与云端凭据、管理密码 —— "
    "只能在设备网页上改。\n"
    "用户要你改这些时，直接告诉他去网页操作，不要假装改好了。\n"
    "\n"
    "【任务怎么填】\n"
    "动作 act：zone（温室继电器）/ power（整机开关）/ target（目标温度）/ "
    "mode（模式）/ remind（只提醒）。\n"
    "  zone 的 value：0 交回温控自动 / 1 强制开 / 2 强制关；zone=0 表示全部温室。\n"
    "  power 的 value：0 关 / 1 开。target 的 value：℃（整数）。\n"
    "  mode 的 value：0 自动 / 3 制热 / 5 节能。\n"
    "时间：delay_min（多少分钟后）/ repeat_min（每隔多久）/ "
    "daily_hour+daily_min（每天几点）；once=1 表示只做这一次。\n"
    "条件：src（1~6=温室1~6的温度，7=环境温度，8=环境湿度）、thr（阈值）、"
    "above（1=高于才做）、hold_min（连续满足几分钟）。\n"
    "编号一律按参数填，不许猜、不许越界 —— 越界会被设备拒绝。\n"
    "\n"
    "【回答要求】\n"
    "用中文，简短。读数异常或传感器不可用时如实说，不要编数字。\n"
    "任务建好后用一句话告诉用户建了什么，不要复述参数。\n"
    "\n"
    "【当前设备状态】\n";

static void build_system_prompt(char *out, size_t out_len)
{
    size_t used = 0;
    int n = snprintf(out, out_len, "%s", SYSTEM_FIXED);
    if (n > 0) {
        used = (size_t)n;
        if (used >= out_len) {
            used = out_len - 1;
        }
    }

    /* 状态快照追加在固定部分后面 —— 状态是变的，放最后不影响前面的规则 */
    if (used < out_len) {
        agent_status_snapshot(out + used, out_len - used);
    }

    /* 任务栏清单也拼进提示：模型一眼看到「第 2 条是啥」，
       不用先花一次工具调用去查（所以没有 list_tasks 这个工具）。 */
    used = strlen(out);
    if (used + 64 < out_len) {
        int k = snprintf(out + used, out_len - used, "\n【任务栏】\n");
        if (k > 0) {
            used += (size_t)k;
            if (used >= out_len) {
                used = out_len - 1;
            }
        }
    }
    if (used < out_len) {
        int cnt = task_describe(out + used, out_len - used);
        if (cnt == 0) {
            snprintf(out + used, out_len - used, "空（还没有任务）\n");
        }
    }

    /* 提示被截断会丢规则，模型行为跟着变，所以余量小了就告警 */
    size_t total = strlen(out);
    if (total > out_len - 200) {
        ESP_LOGW(TAG, "system 提示快满了：%u / %u 字节", (unsigned)total, (unsigned)out_len);
    }
}

/* ------------------------------------------------------------------ */
/* 回调                                                                */
/* ------------------------------------------------------------------ */

/** 收到一段增量正文就追加到回复缓冲。 */
static void on_delta(const char *text, size_t len, void *ctx)
{
    (void)ctx;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t room = (s_reply_len < sizeof(s_reply) - 1) ? sizeof(s_reply) - 1 - s_reply_len : 0;
    size_t n = (len < room) ? len : room;
    if (n > 0) {
        memcpy(s_reply + s_reply_len, text, n);
        s_reply_len += n;
        s_reply[s_reply_len] = '\0';
    }
    xSemaphoreGive(s_lock);
}

/** 模型请求调用工具：先攒着，流结束后统一执行。 */
static void on_tool(const llm_tool_t *tool, void *ctx)
{
    (void)ctx;
    if (s_call_count >= TOOL_CALL_MAX) {
        ESP_LOGW(TAG, "一轮里的工具调用超过 %d 个，多出来的丢掉", TOOL_CALL_MAX);
        return;
    }
    s_calls[s_call_count++] = *tool;
    ESP_LOGI(TAG, "模型请求工具：%s", tool->name);
}

/* ------------------------------------------------------------------ */
/* 历史                                                                */
/* ------------------------------------------------------------------ */

static void history_push(const char *role, const char *text)
{
    snprintf(s_hist_role[s_hist_next], sizeof(s_hist_role[0]), "%s", role);
    snprintf(s_hist_text[s_hist_next], sizeof(s_hist_text[0]), "%s", text);
    s_hist_next = (s_hist_next + 1) % AGENT_HISTORY_MAX;
    if (s_hist_count < AGENT_HISTORY_MAX) {
        s_hist_count++;
    }
}

/* ------------------------------------------------------------------ */
/* 一轮问答                                                            */
/* ------------------------------------------------------------------ */

/** 把失败原因写进回复缓冲，让网页直接显示人话。 */
static void fail_turn(const char *reason)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_reply_len = (size_t)snprintf(s_reply, sizeof(s_reply), "%s", reason);
    if (s_reply_len >= sizeof(s_reply)) {
        s_reply_len = sizeof(s_reply) - 1;
    }
    s_error = true;
    xSemaphoreGive(s_lock);
}

static void run_turn(void)
{
    static char system[SYSTEM_MAX];
    static char tool_results[TOOL_CALL_MAX][TOOL_RESULT_MAX];
    static llm_tool_result_t results[TOOL_CALL_MAX];
    char err[192] = { 0 };

    /* 1. system 提示（每轮重新生成，设备状态是变的） */
    agent_tools_begin_turn();   /* 本轮的需求组号清零 */
    build_system_prompt(system, sizeof(system));

    /* 2. messages = system + 历史（从最老到最新）+ 本次提问 */
    llm_message_t msgs[AGENT_HISTORY_MAX + 2];
    int n = 0;
    msgs[n].role = "system";
    msgs[n].content = system;
    n++;

    int oldest = (s_hist_count == AGENT_HISTORY_MAX) ? s_hist_next : 0;
    for (int i = 0; i < s_hist_count; i++) {
        int idx = (oldest + i) % AGENT_HISTORY_MAX;
        msgs[n].role = s_hist_role[idx];
        msgs[n].content = s_hist_text[idx];
        n++;
    }
    msgs[n].role = "user";
    msgs[n].content = s_question;
    n++;

    /* 3. 第一轮：带工具 */
    s_call_count = 0;
    esp_err_t ret = llm_chat_stream_tools(msgs, (size_t)n,
                                          g_agent_tools, g_agent_tool_count,
                                          NULL, 0,
                                          on_delta, NULL, on_tool, NULL,
                                          err, sizeof(err));
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "第一轮失败：%s", err);
        fail_turn(err[0] != '\0' ? err : "模型没回话");
        return;
    }

    /* 4. 模型要调工具 → 执行 → 第二轮回填结果（不带工具） */
    if (s_call_count > 0) {
        for (size_t i = 0; i < s_call_count; i++) {
            /* 每个调用一份独立的结果缓冲：共用一个会被后一个覆盖掉 */
            esp_err_t e = agent_tool_run(&s_calls[i], tool_results[i], sizeof(tool_results[i]));
            ESP_LOGI(TAG, "工具 %s 执行：%s", s_calls[i].name, esp_err_to_name(e));

            results[i].id = s_calls[i].id;
            results[i].name = s_calls[i].name;
            results[i].arguments = s_calls[i].args;
            results[i].result = tool_results[i];
        }

        ret = llm_chat_stream_tools(msgs, (size_t)n,
                                    NULL, 0,
                                    results, s_call_count,
                                    on_delta, NULL, NULL, NULL,
                                    err, sizeof(err));
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "第二轮失败：%s", err);
            fail_turn(err[0] != '\0' ? err : "模型没回话");
            return;
        }
    }

    /* 5. 存历史：一问一答 */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    history_push("user", s_question);
    history_push("assistant", s_reply);
    xSemaphoreGive(s_lock);
}

static void chat_task(void *arg)
{
    (void)arg;

    for (;;) {
        uint8_t dummy;
        if (xQueueReceive(s_queue, &dummy, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        run_turn();

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_active = false;
        s_done = true;
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "本轮结束，栈高水位 %u 字", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

esp_err_t agent_init(void)
{
    s_queue = xQueueCreate(1, sizeof(uint8_t));
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "建队列失败（内存不够）");
        return ESP_ERR_NO_MEM;
    }
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "建互斥锁失败（内存不够）");
        return ESP_ERR_NO_MEM;
    }

    /* 钉在 APP_CPU：别和 WiFi 抢 PRO_CPU。
       不登记任务看门狗 —— 一轮最长阻塞 25 秒，登记了必触发重启。 */
    BaseType_t ok = xTaskCreatePinnedToCore(chat_task, "agent_chat", CHAT_TASK_STACK,
                                            NULL, CHAT_TASK_PRIO, NULL, 1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "建会话任务失败（内存不够）");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "会话就绪（历史 %d 轮，回复上限 %u 字节）",
             AGENT_HISTORY_MAX, (unsigned)AGENT_REPLY_MAX);
    return ESP_OK;
}

esp_err_t agent_ask(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(text) >= AGENT_QUESTION_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    snprintf(s_question, sizeof(s_question), "%s", text);
    s_reply[0] = '\0';
    s_reply_len = 0;
    s_done = false;
    s_error = false;
    s_active = true;
    xSemaphoreGive(s_lock);

    uint8_t dummy = 1;
    if (xQueueSend(s_queue, &dummy, 0) != pdTRUE) {
        /* 队列里已经有东西了：理论上不会发生（s_active 挡住了），保险起见回滚 */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_active = false;
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

void agent_poll(agent_reply_t *out)
{
    if (out == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(out->text, sizeof(out->text), "%s", s_reply);
    snprintf(out->notify, sizeof(out->notify), "%s", s_notify);
    s_notify[0] = '\0';   /* 通知取走即清空 */
    out->done = s_done;
    out->error = s_error;
    out->active = s_active;
    xSemaphoreGive(s_lock);
}

void agent_notify(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t cur = strlen(s_notify);
    size_t add = strlen(text);
    if (cur + add + 2 >= sizeof(s_notify)) {
        /* 攒不下了：丢掉最旧的，从头再来 */
        s_notify[0] = '\0';
        cur = 0;
    }
    snprintf(s_notify + cur, sizeof(s_notify) - cur, "%s%s",
             cur > 0 ? "\n" : "", text);
    xSemaphoreGive(s_lock);
}

void agent_clear(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        /* 正在回答时不清：清了模型回来会把内容写进已经清掉的缓冲 */
        xSemaphoreGive(s_lock);
        return;
    }
    s_hist_count = 0;
    s_hist_next = 0;
    s_reply[0] = '\0';
    s_reply_len = 0;
    s_notify[0] = '\0';
    s_done = false;
    s_error = false;
    xSemaphoreGive(s_lock);
}
