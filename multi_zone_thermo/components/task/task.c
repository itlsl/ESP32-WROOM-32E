/**
 * @file task.c
 * @brief 任务表：定时 / 条件 / 流程三类，以及任务栏队列。
 *
 * 这一层是「纯逻辑 + 内存表」，不碰硬件。硬件动作在 task_sched.c 里执行，
 * 持久化在 task_store.c 里。这么分是为了让这一层能在主机上做单元测试。
 *
 * 两条贯穿全局的规矩：
 *
 * 1. **任务表是静态数组**，直接从内部 RAM 里扣（每条约 380 字节 × 12 条
 *    约 4.6KB）。静态区每一字节都是从堆里抠出来的，而这台设备没有 PSRAM，
 *    TLS 握手要十几 KB 连续堆。
 *
 * 2. **NVS 写在锁外**：写一次要几毫秒到几十毫秒，拿着任务表的锁写会让
 *    调度线程干等。所以改动先记账（task_mark_save），出了锁再统一写
 *    （task_flush_pending）。
 */
#include "task_internal.h"

#include "arb.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

static const char *TAG = "task";

/* ---------------------------------------------------------------- 状态 */

/** 任务表本体。 */
static task_t s_tasks[TASK_MAX];
static int s_count;
static uint32_t s_next_id = 1;
static uint32_t s_next_group = 1;
static uint32_t s_next_pos = 1;

/** 任务栏队列：用户看到的几张卡片。 */
static task_card_t s_queue[TASK_GROUP_MAX];
static int s_queue_count;

/** 待落盘的改动清单。 */
static uint32_t s_pend_save[TASK_MAX];
static int s_pend_save_count;
static uint32_t s_pend_remove[TASK_MAX];
static int s_pend_remove_count;

/** 注入的时间源与通知回调。 */
static task_now_cb_t s_now_cb;
static task_notify_cb_t s_notify_cb;
static void *s_notify_ctx;

/* ---------------------------------------------------------------- 工具 */

/** 往缓冲里追加一段格式化文本。满了就停。 */
static void say(char *buf, size_t len, const char *fmt, ...)
{
    if (buf == NULL || len == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, len, fmt, ap);
    va_end(ap);
}

/**
 * @brief 拷一段文本，超长就截断（并保证结尾是 NUL）。
 *
 * 中文一个字 3 字节，截断可能落在半个字上 —— 对 UTF-8 来说半个字是乱码。
 * 所以往后回退到字符边界。
 */
static void copy_text(char *dst, size_t dst_len, const char *src)
{
    if (dst == NULL || dst_len == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_len) {
        n = dst_len - 1;
        /* 回退到 UTF-8 字符边界：dst[n] 是续字节说明这个字被切了一半 */
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ---------------------------------------------------------------- 落盘记账 */

static bool pend_add(uint32_t *list, int *count, int max, uint32_t id)
{
    for (int i = 0; i < *count; i++) {
        if (list[i] == id) {
            return true; /* 已经在清单里了 */
        }
    }
    if (*count >= max) {
        return false;
    }
    list[(*count)++] = id;
    return true;
}

void task_mark_save(uint32_t id)
{
    pend_add(s_pend_save, &s_pend_save_count, TASK_MAX, id);
    /* 要保存就不用删了 */
    for (int i = 0; i < s_pend_remove_count; i++) {
        if (s_pend_remove[i] == id) {
            s_pend_remove[i] = s_pend_remove[s_pend_remove_count - 1];
            s_pend_remove_count--;
            break;
        }
    }
}

void task_mark_remove(uint32_t id)
{
    pend_add(s_pend_remove, &s_pend_remove_count, TASK_MAX, id);
    for (int i = 0; i < s_pend_save_count; i++) {
        if (s_pend_save[i] == id) {
            s_pend_save[i] = s_pend_save[s_pend_save_count - 1];
            s_pend_save_count--;
            break;
        }
    }
}

void task_flush_pending(void)
{
    /* 拷出来再写：写 NVS 时不能拿着任务表的锁 */
    uint32_t save[TASK_MAX];
    uint32_t remove[TASK_MAX];
    int save_n = s_pend_save_count;
    int remove_n = s_pend_remove_count;
    for (int i = 0; i < save_n; i++) {
        save[i] = s_pend_save[i];
    }
    for (int i = 0; i < remove_n; i++) {
        remove[i] = s_pend_remove[i];
    }
    s_pend_save_count = 0;
    s_pend_remove_count = 0;

    for (int i = 0; i < remove_n; i++) {
        task_store_remove(remove[i]);
    }
    for (int i = 0; i < save_n; i++) {
        task_t snapshot;
        if (task_snapshot(save[i], &snapshot)) {
            task_store_save(&snapshot);
        }
    }
}

/* ---------------------------------------------------------------- 队列 */

/** 队列里找某个组号，返回它的位置（-1 = 没有）。 */
static int queue_find(uint32_t group_id)
{
    for (int i = 0; i < s_queue_count; i++) {
        if (s_queue[i].group_id == group_id) {
            return i;
        }
    }
    return -1;
}

static void queue_remove_at(int index)
{
    if (index < 0 || index >= s_queue_count) {
        return;
    }
    memmove(&s_queue[index], &s_queue[index + 1],
            (size_t)(s_queue_count - index - 1) * sizeof(task_card_t));
    s_queue_count--;
}

static void queue_insert_at(int index, const task_card_t *card)
{
    if (s_queue_count >= TASK_GROUP_MAX) {
        return;
    }
    if (index < 0) {
        index = 0;
    }
    if (index > s_queue_count) {
        index = s_queue_count;
    }
    memmove(&s_queue[index + 1], &s_queue[index],
            (size_t)(s_queue_count - index) * sizeof(task_card_t));
    s_queue[index] = *card;
    s_queue_count++;
}

/** 某个组底下有几条规则。 */
static int group_rule_count(uint32_t gid)
{
    int n = 0;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].group_id == gid) {
            n++;
        }
    }
    return n;
}

int task_queue_count(void)
{
    return s_queue_count;
}

esp_err_t task_queue_at(int index, task_card_t *out)
{
    if (out == NULL || index < 0 || index >= s_queue_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = s_queue[index];
    return ESP_OK;
}

esp_err_t task_queue_push(const task_card_t *card)
{
    if (card == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_queue_count >= TASK_GROUP_MAX) {
        return ESP_ERR_NO_MEM;
    }
    s_queue[s_queue_count++] = *card;
    return ESP_OK;
}

esp_err_t task_queue_remove(int index)
{
    if (index < 0 || index >= s_queue_count) {
        return ESP_ERR_INVALID_ARG;
    }
    queue_remove_at(index);
    return ESP_OK;
}

uint32_t task_queue_group_id(int index)
{
    if (index < 0 || index >= s_queue_count) {
        return 0;
    }
    return s_queue[index].group_id;
}

/* ---------------------------------------------------------------- 时间 */

/** 现在几点（epoch 秒）；没有墙钟时返回 -1。 */
static int64_t now_sec(void)
{
    if (s_now_cb == NULL) {
        return -1;
    }
    return s_now_cb();
}

int64_t task_now(void)
{
    return now_sec();
}

/**
 * @brief 「每天 HH:MM」换算成下一个到期的时刻（本地时区 UTC+8）。
 */
static int64_t next_daily(int64_t now, int hour, int min)
{
    int64_t local = now + TASK_TZ_OFFSET_SEC;
    int64_t day_start = (local / 86400) * 86400;
    int64_t target = day_start + (int64_t)hour * 3600 + (int64_t)min * 60;
    if (target <= local) {
        target += 86400; /* 今天这个点已经过了，等明天 */
    }
    return target - TASK_TZ_OFFSET_SEC;
}

int64_t task_next_daily(int64_t now, int hour, int min)
{
    return next_daily(now, hour, min);
}

/**
 * @brief 「只此一次」的时刻：今天几点几分 / 明天几点几分 / 后天几点几分。
 *
 * ⚠️ **「今晚9点」和「明晚9点」时刻一样、日子不同** —— 只看几点分不出来。
 * `day_offset` 就是模型说明「是哪一天」用的：
 *   - 0 → **下一个**该时刻；
 *   - 1 → 明天该时刻（不管今天过没过）；
 *   - N → 今天+N 天该时刻。
 *
 * 少了 day_offset 会怎样：晚上8点建「明天9点」，「下一个9点」= 今天9点 ——
 * 任务当天晚上就执行了（源项目 2026-12-03 实测踩过）。
 */
static int64_t once_at(int64_t now, int hour, int min, int32_t day_offset)
{
    int64_t local = now + TASK_TZ_OFFSET_SEC;
    int64_t day_start = (local / 86400) * 86400;
    int64_t target = day_start + (int64_t)hour * 3600 + (int64_t)min * 60;
    if (day_offset > 0) {
        target += (int64_t)day_offset * 86400;
    } else if (target <= local) {
        target += 86400;
    }
    return target - TASK_TZ_OFFSET_SEC;
}

/* ---------------------------------------------------------------- 判定 */

/**
 * @brief 判定一个动作合不合法。
 *
 * **一律拒绝，不钳制** —— 钳到边界等于「模型想说 3 号，结果建成了 1 号」，
 * 这种偏差比直接拒绝更糟（用户以为建成了，其实动的是别的路）。
 */
static bool check_action(const task_action_t *a, char *reason, size_t len)
{
    switch ((task_act_t)a->act) {
    case TASK_ACT_ZONE:
        if (a->zone < ZONE_CH_ALL || a->zone > 6) {
            say(reason, len, "温室编号只能是 0（全部）或 1~6");
            return false;
        }
        if (a->value < 0 || a->value > 2) {
            say(reason, len, "继电器动作只能是 0（交回自动）、1（强制开）、2（强制关）");
            return false;
        }
        return true;
    case TASK_ACT_POWER:
        if (a->value != 0 && a->value != 1) {
            say(reason, len, "整机开关只能是 0（关）或 1（开）");
            return false;
        }
        return true;
    case TASK_ACT_TARGET:
        if (a->value < 0 || a->value > 100) {
            say(reason, len, "目标温度只能在 0~100℃ 之间");
            return false;
        }
        return true;
    case TASK_ACT_MODE:
        if (a->value != 0 && a->value != 2 && a->value != 3 &&
            a->value != 4 && a->value != 5) {
            say(reason, len, "模式只能是 0 自动 / 2 制冷 / 3 制热 / 4 通风 / 5 节能");
            return false;
        }
        return true;
    case TASK_ACT_REMIND:
        return true;
    default:
        say(reason, len, "不认识的动作");
        return false;
    }
}

/**
 * @brief 判定一个条件合不合法。
 *
 * 阈值范围按源分：温度 -10~100℃，湿度 0~100%RH。
 */
static bool check_cond(const task_cond_t *c, char *reason, size_t len)
{
    if (c->src >= COND_SRC_COUNT) {
        say(reason, len, "不认识的条件数据源");
        return false;
    }
    if (c->src == COND_SRC_NONE) {
        return true; /* 无条件 */
    }
    if (task_cond_is_humidity(c->src)) {
        if (c->thr < COND_HUMI_MIN_PCT || c->thr > COND_HUMI_MAX_PCT) {
            say(reason, len, "湿度阈值要在 0~100%% 之间");
            return false;
        }
    } else {
        if (c->thr < COND_TEMP_MIN_C || c->thr > COND_TEMP_MAX_C) {
            say(reason, len, "温度阈值要在 %.0f~%.0f℃ 之间", COND_TEMP_MIN_C, COND_TEMP_MAX_C);
            return false;
        }
    }
    if (c->hold_sec < 0 || c->hold_sec > COND_HOLD_MAX_SEC) {
        say(reason, len, "条件持续时间最多 24 小时");
        return false;
    }
    return true;
}

esp_err_t task_check(task_req_t *req, char *reason, size_t reason_len)
{
    if (req == NULL) {
        say(reason, reason_len, "请求是空的");
        return ESP_ERR_INVALID_ARG;
    }
    if (req->type >= TASK_TYPE_COUNT) {
        say(reason, reason_len, "不认识的任务类型");
        return ESP_ERR_INVALID_ARG;
    }
    if (req->title[0] == '\0') {
        say(reason, reason_len, "任务得有个标题");
        return ESP_ERR_INVALID_ARG;
    }

    /* ---- 动作 ---- */
    if (req->type != TASK_TYPE_FLOW) {
        if (!check_action(&req->act, reason, reason_len)) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    switch ((task_type_t)req->type) {
    case TASK_TYPE_TIMER: {
        bool has_delay = req->delay_minutes > 0;
        bool has_daily = req->daily_hour >= 0 && req->daily_min >= 0;
        /* 改任务时用户没提时间 → keep_due_at 带上原来的到期时刻 */
        bool has_keep = req->keep_due_at > 0;
        if (has_delay && has_daily) {
            say(reason, reason_len, "「多久以后」和「每天几点」只能给一个");
            return ESP_ERR_INVALID_ARG;
        }
        if (has_keep && (has_delay || has_daily)) {
            say(reason, reason_len, "沿用原来的时间和给个新的时间只能选一个");
            return ESP_ERR_INVALID_ARG;
        }
        if (req->day_offset < 0 || req->day_offset > 365) {
            say(reason, reason_len, "推迟的天数最多 365 天");
            return ESP_ERR_INVALID_ARG;
        }
        if (!has_delay && !has_daily && !has_keep) {
            say(reason, reason_len, "定时任务得说清楚什么时候做");
            return ESP_ERR_INVALID_ARG;
        }
        if (has_delay) {
            if (req->delay_minutes > 43200) {
                say(reason, reason_len, "延迟最多 30 天（43200 分钟）");
                return ESP_ERR_INVALID_ARG;
            }
            if (req->repeat_minutes > 0 && req->repeat_minutes < 5) {
                say(reason, reason_len, "重复间隔至少 5 分钟");
                return ESP_ERR_INVALID_ARG;
            }
            if (req->repeat_minutes > 43200) {
                say(reason, reason_len, "重复间隔最多 30 天");
                return ESP_ERR_INVALID_ARG;
            }
        }
        if (has_daily) {
            if (req->daily_hour > 23 || req->daily_min > 59) {
                say(reason, reason_len, "每天的时间不合法");
                return ESP_ERR_INVALID_ARG;
            }
            if (req->repeat_minutes > 0) {
                say(reason, reason_len, "「每天几点」本身就是重复，不用再给重复间隔");
                return ESP_ERR_INVALID_ARG;
            }
        }
        break;
    }
    case TASK_TYPE_COND: {
        if (!check_cond(&req->cond, reason, reason_len)) {
            return ESP_ERR_INVALID_ARG;
        }
        if (req->cond.src == COND_SRC_NONE) {
            say(reason, reason_len, "条件任务得说清楚盯哪个读数");
            return ESP_ERR_INVALID_ARG;
        }
        if (req->delay_minutes > 0 || req->repeat_minutes > 0 ||
            req->daily_hour >= 0 || req->keep_due_at > 0) {
            say(reason, reason_len, "条件任务不用给时间，它自己会等条件满足");
            return ESP_ERR_INVALID_ARG;
        }
        break;
    }
    case TASK_TYPE_FLOW: {
        if (req->step_count == 0 || req->step_count > TASK_STEP_MAX) {
            say(reason, reason_len, "流程任务要有 1~%d 步", TASK_STEP_MAX);
            return ESP_ERR_INVALID_ARG;
        }
        if (req->repeat_minutes > 0) {
            say(reason, reason_len, "流程任务不支持重复");
            return ESP_ERR_INVALID_ARG;
        }
        bool has_delay = req->delay_minutes > 0;
        bool has_daily = req->daily_hour >= 0 && req->daily_min >= 0;
        bool has_keep = req->keep_due_at > 0;
        if (has_delay && has_daily) {
            say(reason, reason_len, "「多久以后」和「每天几点」只能给一个");
            return ESP_ERR_INVALID_ARG;
        }
        if (has_keep && (has_delay || has_daily)) {
            say(reason, reason_len, "沿用原来的时间和给个新的时间只能选一个");
            return ESP_ERR_INVALID_ARG;
        }
        if (req->delay_minutes > 43200) {
            say(reason, reason_len, "延迟最多 30 天（43200 分钟）");
            return ESP_ERR_INVALID_ARG;
        }
        for (int i = 0; i < req->step_count; i++) {
            if (!check_action(&req->steps[i].act, reason, reason_len)) {
                return ESP_ERR_INVALID_ARG;
            }
            if (req->steps[i].wait_sec < 0 || req->steps[i].wait_sec > TASK_STEP_WAIT_MAX) {
                say(reason, reason_len, "第 %d 步的等待时间不合法（0~%d 秒）", i + 1,
                    TASK_STEP_WAIT_MAX);
                return ESP_ERR_INVALID_ARG;
            }
            if (!check_cond(&req->steps[i].cond, reason, reason_len)) {
                return ESP_ERR_INVALID_ARG;
            }
        }
        break;
    }
    default:
        say(reason, reason_len, "不认识的任务类型");
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

/* ---------------------------------------------------------------- 叶子 */

/**
 * @brief 一个动作会动到哪些资源（掩码）。
 *
 * 「全部温室」是 bit0~5 全置上 —— 掩码方案下不用拆成六片叶子。
 */
static uint16_t action_mask(const task_action_t *a)
{
    if (a == NULL) {
        return 0;
    }
    switch ((task_act_t)a->act) {
    case TASK_ACT_ZONE:
        if (a->zone == ZONE_CH_ALL) {
            return ARB_MASK_ZONE_ALL;
        }
        if (a->zone >= 1 && a->zone <= 6) {
            return (uint16_t)(1u << (a->zone - 1));
        }
        return 0;
    case TASK_ACT_POWER:
        return ARB_MASK_POWER;
    case TASK_ACT_TARGET:
        return ARB_MASK_TARGET;
    case TASK_ACT_MODE:
        return ARB_MASK_MODE;
    default:
        return 0; /* 提醒不碰硬件 */
    }
}

/** 填一片叶子。 */
static void leaf_fill(task_leaf_t *l, const task_action_t *a, int64_t t0, int64_t t1,
                       uint8_t timed, const task_cond_t *cond, uint8_t step_index)
{
    memset(l, 0, sizeof(*l));
    l->timed = timed;
    l->step_index = step_index;
    l->t0 = t0;
    l->t1 = t1;
    l->res_mask = action_mask(a);
    l->value = (uint8_t)a->value;

    if (cond != NULL) {
        l->cond_src = cond->src;
        l->cond_above = cond->above;
        l->cond_thr = cond->thr;
    }
}

/**
 * @brief 流程任务的触发时刻。
 *
 * 流程的时间线是累加的：步骤 k 的执行时刻 = 触发时刻 + Σ(wait_sec[0..k])。
 *
 * 还没跑的时候 `due_at` 就是触发时刻；正在跑的时候 `due_at` 是**下一步**的
 * 执行时刻，要倒推回触发时刻。
 */
static int64_t flow_trigger_at(const task_t *t)
{
    if (t->state == TASK_ST_RUNNING) {
        int64_t trigger = t->due_at;
        int upto = t->cur_step;
        if (upto >= t->step_count) {
            upto = t->step_count - 1;
        }
        for (int i = 0; i <= upto && i < TASK_STEP_MAX; i++) {
            trigger -= t->steps[i].wait_sec;
        }
        return trigger;
    }
    return t->due_at;
}

/**
 * @brief 把一个动作展开成叶子。
 *
 * **掩码方案：一个动作恒等于一片叶子。**
 * 「全部温室」是 bit0~5 全置上的一片，不是六片 —— 流程 6 步就是 6 片，
 * 而不是源项目的 36 片。
 */
int task_leaves(const task_t *t, task_leaf_t *out, int max)
{
    if (t == NULL || out == NULL || max <= 0) {
        return 0;
    }
    int n = 0;

    if (t->type != TASK_TYPE_FLOW) {
        if (t->type == TASK_TYPE_COND) {
            /* 条件任务：条件成立期间一直生效，没有确切的起止时刻 */
            leaf_fill(&out[0], &t->action, 0, 0, 0, &t->cond, 0);
            return (out[0].res_mask != 0) ? 1 : 0;
        }
        /* 定时任务：到点写入一次，那一秒的窗口 */
        leaf_fill(&out[0], &t->action, t->due_at, t->due_at + 1, 1, NULL, 0);
        return (out[0].res_mask != 0) ? 1 : 0;
    }

    /* 流程任务：每步一片。步不带条件 = 定时叶子，带条件 = 条件叶子。 */
    int64_t trigger = flow_trigger_at(t);
    int64_t acc = trigger;
    for (int i = 0; i < t->step_count && i < TASK_STEP_MAX && n < max; i++) {
        const task_step_t *s = &t->steps[i];
        acc += s->wait_sec; /* 这一步的执行时刻 */

        if (s->cond.src != COND_SRC_NONE) {
            leaf_fill(&out[n], &s->act, 0, 0, 0, &s->cond, (uint8_t)i);
        } else {
            leaf_fill(&out[n], &s->act, acc, acc + 1, 1, NULL, (uint8_t)i);
        }
        if (out[n].res_mask != 0) {
            n++;
        }
    }
    return n;
}

bool task_is_once(const task_t *t)
{
    if (t == NULL) {
        return false;
    }
    switch ((task_type_t)t->type) {
    case TASK_TYPE_TIMER:
        /* 有重复间隔（或每天几点）的定时是循环的，其余是只做一次 */
        return t->period_sec <= 0;
    case TASK_TYPE_FLOW:
        return true; /* 一串动作走完就完了 */
    case TASK_TYPE_COND:
        return false; /* 一直盯着条件，等下一次触发 */
    default:
        return false;
    }
}

/* ---------------------------------------------------------------- 人话版 */

/** 「动作」说成人话。 */
static void describe_action(const task_action_t *a, char *buf, size_t len)
{
    if (a == NULL) {
        say(buf, len, "无动作");
        return;
    }
    switch ((task_act_t)a->act) {
    case TASK_ACT_ZONE:
        if (a->zone == ZONE_CH_ALL) {
            say(buf, len, "全部温室%s",
                a->value == 1 ? "强制加热" : (a->value == 2 ? "强制停止加热" : "交回温控"));
        } else {
            say(buf, len, "温室%d%s",
                a->zone,
                a->value == 1 ? "强制加热" : (a->value == 2 ? "强制停止加热" : "交回温控"));
        }
        break;
    case TASK_ACT_POWER:
        say(buf, len, "整机温控%s", a->value ? "开机" : "关机");
        break;
    case TASK_ACT_TARGET:
        say(buf, len, "目标温度改成 %d℃", a->value);
        break;
    case TASK_ACT_MODE:
        switch (a->value) {
        case 0: say(buf, len, "模式切到自动"); break;
        case 2: say(buf, len, "模式切到制冷"); break;
        case 3: say(buf, len, "模式切到制热"); break;
        case 4: say(buf, len, "模式切到通风"); break;
        case 5: say(buf, len, "模式切到节能"); break;
        default: say(buf, len, "模式切到 %d", a->value); break;
        }
        break;
    case TASK_ACT_REMIND:
        say(buf, len, "发一条提醒");
        break;
    default:
        say(buf, len, "无动作");
        break;
    }
}

/** 流程的步骤串。 */
static void describe_flow(const task_t *t, char *buf, size_t len)
{
    if (t == NULL) {
        say(buf, len, "");
        return;
    }
    size_t used = 0;
    buf[0] = '\0';
    say(buf, len, "共%d步", t->step_count);
    used = strlen(buf);
    for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
        char one[64];
        describe_action(&t->steps[i].act, one, sizeof(one));
        if (used + 80 >= len) {
            break;
        }
        int n = snprintf(buf + used, len - used, "%s第%d步 %s", (i == 0) ? "：" : "，", i + 1, one);
        if (n <= 0) {
            break;
        }
        used += (size_t)n;
    }
}

/** 「什么时候做」说成人话（机器味，给模型看）。 */
static void describe_when(const task_t *t, char *buf, size_t len)
{
    if (t == NULL) {
        say(buf, len, "");
        return;
    }
    switch ((task_type_t)t->type) {
    case TASK_TYPE_TIMER:
        if (t->period_sec > 0 && t->period_sec != 86400) {
            say(buf, len, "每%d分钟一次", t->period_sec / 60);
        } else if (t->daily_hour != 0xFF) {
            say(buf, len, "每天%02d:%02d", t->daily_hour, t->daily_min);
        } else {
            say(buf, len, "只做一次");
        }
        break;
    case TASK_TYPE_COND:
        say(buf, len, "%s %s%.1f 持续%d秒",
            task_cond_src_name(t->cond.src),
            t->cond.above ? "高于" : "低于",
            t->cond.thr, (int)t->cond.hold_sec);
        break;
    case TASK_TYPE_FLOW:
        if (t->daily_hour != 0xFF) {
            say(buf, len, "每天%02d:%02d", t->daily_hour, t->daily_min);
        } else {
            say(buf, len, "只做一次");
        }
        break;
    default:
        say(buf, len, "");
        break;
    }
}

void task_describe_one(const task_t *t, char *out, size_t len)
{
    if (t == NULL || out == NULL || len == 0) {
        return;
    }
    out[0] = '\0';
    char act[160];
    if (t->type == TASK_TYPE_FLOW) {
        describe_flow(t, act, sizeof(act));
    } else {
        describe_action(&t->action, act, sizeof(act));
    }
    char when[96];
    describe_when(t, when, sizeof(when));
    say(out, len, "%s → %s", when, act);
}

void task_describe_action(const task_t *t, char *out, size_t len)
{
    if (t == NULL || out == NULL || len == 0) {
        return;
    }
    if (t->type == TASK_TYPE_FLOW) {
        describe_flow(t, out, len);
    } else {
        describe_action(&t->action, out, len);
    }
}

void task_describe_when(const task_t *t, char *out, size_t len)
{
    if (t == NULL || out == NULL || len == 0) {
        return;
    }
    describe_when(t, out, len);
}

/** 「什么时候做」说成人话（给人看的，带「还有多久」）。 */
static void describe_when_user(const task_t *t, char *buf, size_t len)
{
    if (t == NULL) {
        say(buf, len, "");
        return;
    }
    int64_t now = now_sec();
    switch ((task_type_t)t->type) {
    case TASK_TYPE_TIMER:
        if (t->period_sec > 0 && t->period_sec != 86400) {
            say(buf, len, "每%d分钟一次", t->period_sec / 60);
        } else if (t->daily_hour != 0xFF) {
            say(buf, len, "每天%02d:%02d", t->daily_hour, t->daily_min);
        } else if (now >= 0) {
            int64_t left = t->due_at - now;
            if (left < 0) {
                left = 0;
            }
            int64_t min = left / 60;
            if (min < 60) {
                say(buf, len, "%lld分钟后", (long long)min);
            } else if (min < 60 * 24) {
                say(buf, len, "%lld小时后%lld分", (long long)(min / 60), (long long)(min % 60));
            } else {
                say(buf, len, "%lld天后", (long long)(min / (60 * 24)));
            }
        } else {
            say(buf, len, "只做一次");
        }
        break;
    case TASK_TYPE_COND:
        say(buf, len, "%s %s%.1f℃ 持续%d秒",
            task_cond_src_name(t->cond.src),
            t->cond.above ? "高于" : "低于",
            t->cond.thr, (int)t->cond.hold_sec);
        break;
    case TASK_TYPE_FLOW:
        if (t->daily_hour != 0xFF) {
            say(buf, len, "每天%02d:%02d", t->daily_hour, t->daily_min);
        } else if (now >= 0) {
            int64_t left = t->due_at - now;
            if (left < 0) {
                left = 0;
            }
            say(buf, len, "%lld分钟后", (long long)(left / 60));
        } else {
            say(buf, len, "只做一次");
        }
        break;
    default:
        say(buf, len, "");
        break;
    }
}

/** 流程的步骤串（给人看）。 */
static void describe_flow_steps(const task_t *t, char *out, size_t len)
{
    if (t == NULL || out == NULL || len == 0) {
        return;
    }
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
        char one[64];
        describe_action(&t->steps[i].act, one, sizeof(one));
        if (used + 96 >= len) {
            break;
        }
        int n = snprintf(out + used, len - used, "\n   %d. %s", i + 1, one);
        if (n <= 0) {
            break;
        }
        used += (size_t)n;
        if (t->steps[i].wait_sec > 0) {
            n = snprintf(out + used, len - used, "（先等%ld分钟）",
                         (long)(t->steps[i].wait_sec / 60));
            if (n <= 0) {
                break;
            }
            used += (size_t)n;
        }
    }
}

/** 一张卡片要的几块信息。 */
typedef struct {
    uint32_t group_id;
    uint8_t type_mask;
    uint8_t state_mask;
    const char *title;
    const char *source;
    uint8_t count;
} card_parts_t;

/** 汇总一张卡片底下的规则。 */
static void card_parts(int index, card_parts_t *out)
{
    memset(out, 0, sizeof(*out));
    if (index < 0 || index >= s_queue_count) {
        return;
    }
    const task_card_t *card = &s_queue[index];
    out->group_id = card->group_id;
    out->title = card->title;
    out->source = card->source;
    out->count = card->task_count;
    for (int i = 0; i < card->task_count; i++) {
        const task_t *t = NULL;
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id == card->task_ids[i]) {
                t = &s_tasks[j];
                break;
            }
        }
        if (t == NULL) {
            continue;
        }
        out->type_mask |= (uint8_t)(1u << t->type);
        out->state_mask |= (uint8_t)(1u << t->state);
    }
}

/** 一条需求说成人话（给用户看）。 */
void task_describe_user_one(int index, char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return;
    }
    out[0] = '\0';
    card_parts_t cp;
    card_parts(index, &cp);
    if (cp.group_id == 0) {
        return;
    }

    /* 类型徽章：取组里第一个规则的类型 */
    const char *type_name = "";
    if (cp.type_mask & (1u << TASK_TYPE_TIMER)) {
        type_name = "定时";
    } else if (cp.type_mask & (1u << TASK_TYPE_COND)) {
        type_name = "条件";
    } else if (cp.type_mask & (1u << TASK_TYPE_FLOW)) {
        type_name = "流程";
    }
    /* 状态：任一条暂停就是暂停 */
    const char *state_name = "";
    if (cp.state_mask & (1u << TASK_ST_PAUSED)) {
        state_name = " · 已暂停";
    } else if (cp.state_mask & (1u << TASK_ST_RUNNING)) {
        state_name = " · 运行中";
    }

    size_t used = (size_t)snprintf(out, len, "%d. **%s**（%s%s）", index + 1,
                                    cp.title ? cp.title : "", type_name, state_name);
    if (used >= len) {
        return;
    }

    /* 每条规则一行 */
    for (int i = 0; i < s_queue[index].task_count; i++) {
        const task_t *t = NULL;
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id == s_queue[index].task_ids[i]) {
                t = &s_tasks[j];
                break;
            }
        }
        if (t == NULL) {
            continue;
        }
        char when[96];
        char act[256];
        describe_when_user(t, when, sizeof(when));
        if (t->type == TASK_TYPE_FLOW) {
            describe_flow_steps(t, act, sizeof(act));
        } else {
            describe_action(&t->action, act, sizeof(act));
        }
        if (used + 240 >= len) {
            break;
        }
        int n = snprintf(out + used, len - used, "\n   %s → %s", when, act);
        if (n <= 0) {
            break;
        }
        used += (size_t)n;
    }
}

/** 整个任务栏说成人话（给用户看）。 */
int task_describe_user(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < s_queue_count; i++) {
        char one[512];
        task_describe_user_one(i, one, sizeof(one));
        if (used + strlen(one) + 2 >= len) {
            break;
        }
        int n = snprintf(out + used, len - used, "%s%s", (i == 0) ? "" : "\n", one);
        if (n <= 0) {
            break;
        }
        used += (size_t)n;
    }
    return s_queue_count;
}

/** 任务列表写成一串文字（给模型看）。 */
int task_describe(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    size_t used = 0;
    int written = 0;

    /* 按卡片（需求）输出 —— 用户和模型看到的都是「需求」这一层 */
    for (int i = 0; i < s_queue_count; i++) {
        card_parts_t cp;
        card_parts(i, &cp);
        if (cp.group_id == 0) {
            continue;
        }
        for (int k = 0; k < s_queue[i].task_count; k++) {
            const task_t *t = NULL;
            for (int j = 0; j < s_count; j++) {
                if (s_tasks[j].id == s_queue[i].task_ids[k]) {
                    t = &s_tasks[j];
                    break;
                }
            }
            if (t == NULL) {
                continue;
            }
            char one[256];
            char act[160];
            if (t->type == TASK_TYPE_FLOW) {
                describe_flow(t, act, sizeof(act));
            } else {
                describe_action(&t->action, act, sizeof(act));
            }
            char when[96];
            describe_when(t, when, sizeof(when));
            snprintf(one, sizeof(one), "%d. [%s] %.60s → %.140s",
                     i + 1, task_type_name(t->type), when, act);
            if (used + strlen(one) + 2 >= len) {
                break;
            }
            int n = snprintf(out + used, len - used, "%s%s", (written == 0) ? "" : "\n", one);
            if (n <= 0) {
                break;
            }
            used += (size_t)n;
            written++;
        }
    }
    return written;
}

/* ---------------------------------------------------------------- 增删改 */

/**
 * @brief 回收一条已完成的规则（腾出表位）。
 *
 * 一次性任务执行完会标成 DONE —— 它没有「下一次」，留着是僵尸。
 */
static void reclaim(void)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].state != TASK_ST_DONE) {
            continue;
        }
        uint32_t dead = s_tasks[i].id;
        memmove(&s_tasks[i], &s_tasks[i + 1],
                (size_t)(s_count - i - 1) * sizeof(task_t));
        s_count--;
        task_mark_remove(dead);
        return;
    }
}

/**
 * @brief 腾出一个**需求位**：整条需求都已完成的话，整条删掉。
 *
 * 任务栏满了要挡新需求进来，但已经办完的老需求可以走。
 */
static void reclaim_group(void)
{
    for (int i = 0; i < s_queue_count; i++) {
        uint32_t gid = s_queue[i].group_id;
        bool all_done = true;
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].group_id == gid && s_tasks[j].state != TASK_ST_DONE) {
                all_done = false;
                break;
            }
        }
        if (!all_done) {
            continue;
        }
        uint32_t ids[TASK_RULES_PER_GROUP_MAX];
        int n = s_queue[i].task_count;
        memcpy(ids, s_queue[i].task_ids, sizeof(ids));
        queue_remove_at(i);
        for (int k = 0; k < n; k++) {
            esp_err_t e = task_delete_deferred(ids[k]);
            if (e != ESP_OK) {
                continue;
            }
        }
        return;
    }
}

/** 请求 → 任务条目。 */
static void fill_task(task_t *t, const task_req_t *req, int64_t now)
{
    memset(t, 0, sizeof(*t));
    t->id = s_next_id++;
    t->group_id = req->group_id;
    t->type = req->type;
    t->state = TASK_ST_PENDING;
    t->created_at = now;
    /* 0xFF = 「不用每天几点」—— 0 是合法的「每天 0 点」，不能拿 0 当默认值 */
    t->daily_hour = 0xFF;
    t->daily_min = 0xFF;
    copy_text(t->title, sizeof(t->title), req->title);
    copy_text(t->source, sizeof(t->source), req->source);

    switch ((task_type_t)req->type) {
    case TASK_TYPE_TIMER:
        t->action = req->act;
        if (req->daily_hour >= 0 && req->daily_min >= 0) {
            /* 「每天几点」：把是几点记下来 —— 改任务时要靠它反推 */
            t->daily_hour = (uint8_t)req->daily_hour;
            t->daily_min = (uint8_t)req->daily_min;
            if (req->once) {
                /* 「只此一次」：下一个（或明天的）那个点做一次就完。 */
                t->day_offset = (uint8_t)(req->day_offset > 255 ? 255 : req->day_offset);
                t->due_at = once_at(now, req->daily_hour, req->daily_min, req->day_offset);
                t->period_sec = 0;
            } else {
                t->due_at = next_daily(now, req->daily_hour, req->daily_min);
                t->period_sec = 86400;
            }
        } else if (req->keep_due_at > 0) {
            /* 改任务时用户没提时间 —— 原样保留原来的到期时刻 */
            t->due_at = req->keep_due_at;
            t->period_sec = (req->repeat_minutes > 0) ? req->repeat_minutes * 60 : 0;
        } else {
            t->due_at = now + (int64_t)req->delay_minutes * 60;
            t->period_sec = (req->repeat_minutes > 0) ? req->repeat_minutes * 60 : 0;
        }
        break;
    case TASK_TYPE_COND:
        t->action = req->act;
        t->cond = req->cond;
        break;
    case TASK_TYPE_FLOW:
        t->step_count = req->step_count;
        t->cur_step = 0;
        for (int i = 0; i < req->step_count; i++) {
            t->steps[i] = req->steps[i];
        }
        if (req->daily_hour >= 0 && req->daily_min >= 0) {
            t->daily_hour = (uint8_t)req->daily_hour;
            t->daily_min = (uint8_t)req->daily_min;
            t->due_at = next_daily(now, req->daily_hour, req->daily_min);
            t->period_sec = 86400;
        } else if (req->keep_due_at > 0) {
            t->due_at = req->keep_due_at;
            t->period_sec = 0;
        } else {
            t->due_at = now + (int64_t)req->delay_minutes * 60;
            t->period_sec = 0;
        }
        break;
    default:
        break;
    }
}

/**
 * @brief 建一条规则（**只建规则，不碰卡片**）。
 *
 * 卡片由调用方管 —— 新建任务时卡片插队头，替换任务时卡片插回原来的位置。
 * 拆成两半是因为这两件事要分开控制。
 *
 * 拆开的另一个好处：**能先建新的、成功了再撤旧的**。
 */
static esp_err_t add_rule(task_req_t *req, uint32_t group_id, uint32_t pos, uint32_t *out_id)
{
    int64_t now = now_sec();
    if (now < 0) {
        /* 没有墙钟就没法算「什么时候到期」。条件任务不需要时间，可以建。 */
        if (req->type != TASK_TYPE_COND) {
            return ESP_ERR_INVALID_STATE;
        }
        now = 0;
    }

    if (group_rule_count(group_id) >= TASK_RULES_PER_GROUP_MAX) {
        return ESP_ERR_NO_MEM; /* 一条需求最多 3 条规则 */
    }
    if (s_count >= TASK_MAX) {
        reclaim();
        if (s_count >= TASK_MAX) {
            return ESP_ERR_NO_MEM; /* 表满且没有可回收的已完成任务 */
        }
    }

    task_t *slot = &s_tasks[s_count];
    fill_task(slot, req, now);
    slot->group_id = group_id;
    slot->pos = pos;
    s_count++;

    task_mark_save(slot->id);
    if (out_id != NULL) {
        *out_id = slot->id;
    }
    return ESP_OK;
}

/** 按编号找一条任务（**调用方持有锁**）。 */
static task_t *task_find_locked(uint32_t id)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == id) {
            return &s_tasks[i];
        }
    }
    return NULL;
}

/** 一次最多处理几条冲突。 */
#define CONFLICT_MAX 3

static esp_err_t task_delete_locked(uint32_t id);

/**
 * @brief 处理跟新任务冲突的旧任务：一次性任务当场退场，循环任务留着，并拼一句人话。
 *
 * 规矩只有一条（arb_drop_on_conflict，跟运行期输家用的是同一个判据）：
 *   - 输的一方是**一次性任务** → 删（它没有「下一次」，留着是永远执行不了的僵尸）；
 *   - 输的一方是**循环任务** → 留（这一轮让给后说的，下一轮照常参与）。
 */
static void resolve_conflicts_locked(const task_t *fresh, char *out_text, size_t out_len)
{
    if (fresh == NULL || out_text == NULL || out_len == 0) {
        return;
    }
    out_text[0] = '\0';

    uint32_t ids[CONFLICT_MAX];
    int n = arb_find_older_conflicts(fresh, s_tasks, s_count, ids, CONFLICT_MAX);
    if (n <= 0) {
        return;
    }

    /* ① 先把要退场那条的信息全记下来 —— 删完就找不到了。
     *    （删一条会让后面的任务整体前移，fresh 这个指针随即失效。） */
    char loser_title[TASK_TITLE_MAX];
    char winner_title[TASK_TITLE_MAX];
    bool drop[CONFLICT_MAX];
    uint8_t res = 0;

    loser_title[0] = '\0';
    copy_text(winner_title, sizeof(winner_title), fresh->title);

    for (int i = 0; i < n; i++) {
        const task_t *t = task_find_locked(ids[i]);
        if (t == NULL) {
            drop[i] = false;
            continue;
        }
        drop[i] = arb_drop_on_conflict(t);
        if (loser_title[0] == '\0') {
            copy_text(loser_title, sizeof(loser_title), t->title);
            for (int r = 0; r < ARB_RES_COUNT; r++) {
                if (arb_task_touches(fresh, (uint8_t)r) &&
                    arb_task_touches(t, (uint8_t)r)) {
                    res = (uint8_t)r;
                    break;
                }
            }
        }
    }

    if (loser_title[0] == '\0') {
        return; /* 找出来的都被并发删掉了 */
    }
    bool first_drop = drop[0];

    /* ② 该退场的退场 */
    int dropped = 0;
    for (int i = 0; i < n; i++) {
        if (drop[i]) {
            task_delete_locked(ids[i]);
            dropped++;
        }
    }

    task_conflict_text(loser_title, winner_title, res, first_drop, out_text, out_len);

    /* 一次撞了好几条 —— 补一句，免得用户以为只处理了一条 */
    if (dropped > 1) {
        size_t len = strlen(out_text);
        if (len + 40 < out_len) {
            snprintf(out_text + len, out_len - len, "（另外 %d 条也一起让位了）",
                     dropped - 1);
        }
    }
}

/**
 * @brief 建任务（**调用方持有锁**）。
 */
static esp_err_t task_add_locked(task_req_t *req, uint32_t *out_id,
                                 char *conflict, size_t conflict_len)
{
    /* 组号没给就自己开一个 —— 单独建的一条任务自成一组 */
    if (req->group_id == 0) {
        req->group_id = task_group_alloc();
    }

    /* 这条需求在队列里的位置。没有 = 新需求，要占一个队列格子 */
    int idx = queue_find(req->group_id);
    uint32_t pos;
    if (idx < 0) {
        /* 队列满了先看看有没有办完的老需求能走 */
        if (s_queue_count >= TASK_GROUP_MAX) {
            reclaim_group();
            if (s_queue_count >= TASK_GROUP_MAX) {
                return ESP_ERR_NO_MEM;
            }
        }
        /* 新需求排最前面 —— 位置号取最大的那个 */
        pos = s_next_pos++;
        task_card_t card;
        memset(&card, 0, sizeof(card));
        card.group_id = req->group_id;
        card.pos = pos;
        copy_text(card.title, sizeof(card.title), req->title);
        copy_text(card.source, sizeof(card.source), req->source);
        /* ⚠️ 必须插到**队头**：下面把新规则挂到 s_queue[idx] 上，
           idx 要指向刚建的这张卡片。task_queue_push() 是插队尾的
           （给外部用），用它的话第二条需求的规则会挂到第一张卡片上，
           第二张卡片是空的 —— 网页上就表现为「卡片不见了」。 */
        if (s_queue_count >= TASK_GROUP_MAX) {
            return ESP_ERR_NO_MEM;
        }
        queue_insert_at(0, &card);
        idx = 0; /* 新卡片就在队头 */
    } else {
        if (s_queue[idx].task_count >= TASK_RULES_PER_GROUP_MAX) {
            return ESP_ERR_NO_MEM; /* 一条需求最多 3 条规则 */
        }
        pos = s_queue[idx].pos; /* 同一组里的第 2、3 条规则沿用同一个位置号 */
    }

    uint32_t rule_id = 0;
    esp_err_t err = add_rule(req, req->group_id, pos, &rule_id);
    if (err != ESP_OK) {
        /* 规则没建成 —— 刚给新需求占的队列格子还回去 */
        if (s_queue[idx].task_count == 0) {
            queue_remove_at(idx);
        }
        return err;
    }

    /* 把新规则挂到卡片上 */
    s_queue[idx].task_ids[s_queue[idx].task_count++] = rule_id;
    if (out_id != NULL) {
        *out_id = rule_id;
    }
    ESP_LOGI(TAG, "新建任务 %u（组 %u）：%s", (unsigned)rule_id,
             (unsigned)req->group_id, req->title);

    /* 冲突处理：后说的赢，旧的那条按规矩退场。 */
    if (conflict != NULL && conflict_len > 0 && s_count > 0) {
        resolve_conflicts_locked(&s_tasks[s_count - 1], conflict, conflict_len);
    }
    return ESP_OK;
}

esp_err_t task_add(task_req_t *req, uint32_t *out_id)
{
    char reason[96];
    esp_err_t err = task_check(req, reason, sizeof(reason));
    if (err != ESP_OK) {
        return err;
    }

    char conflict[384] = { 0 };

    task_lock();
    err = task_add_locked(req, out_id, conflict, sizeof(conflict));
    task_unlock();
    task_flush_pending(); /* NVS 写在锁外 */

    /* 任务变了 —— 之前那个「互相顶」可能已经不存在了，把熔断解开 */
    arb_unfreeze_all();

    /* 冲突提示**出了锁再发**：通知回调会去拿会话线程的锁，
       而会话线程建提示词时又会拿任务表的锁 —— 两把锁反着拿会死锁。 */
    if (conflict[0] != '\0') {
        task_notify(conflict);
    }
    return err;
}

/** 删掉一条任务（只动内存，NVS 的删除延后到出了锁再做）。 */
static esp_err_t task_delete_locked(uint32_t id)
{
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id != id) {
            continue;
        }
        uint32_t gid = s_tasks[i].group_id;

        memmove(&s_tasks[i], &s_tasks[i + 1],
                (size_t)(s_count - i - 1) * sizeof(task_t));
        s_count--;
        task_mark_remove(id);

        /* 把卡片上的这条规则摘掉；卡片空了就把卡片也撤了 */
        int q = queue_find(gid);
        if (q >= 0) {
            for (int k = 0; k < s_queue[q].task_count; k++) {
                if (s_queue[q].task_ids[k] != id) {
                    continue;
                }
                memmove(&s_queue[q].task_ids[k], &s_queue[q].task_ids[k + 1],
                        (size_t)(s_queue[q].task_count - k - 1) * sizeof(uint32_t));
                s_queue[q].task_count--;
                break;
            }
            if (s_queue[q].task_count == 0) {
                queue_remove_at(q);
            }
        }
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t task_delete_deferred(uint32_t id)
{
    return task_delete_locked(id);
}

esp_err_t task_delete(uint32_t id)
{
    task_lock();
    esp_err_t err = task_delete_locked(id);
    task_unlock();
    task_flush_pending();

    arb_unfreeze_all();
    return err;
}

uint32_t task_group_alloc(void)
{
    return s_next_group++;
}

esp_err_t task_delete_group(uint32_t group_id)
{
    uint32_t ids[TASK_RULES_PER_GROUP_MAX];
    int n = 0;

    task_lock();
    for (int i = 0; i < s_count && n < TASK_RULES_PER_GROUP_MAX; i++) {
        if (s_tasks[i].group_id == group_id) {
            ids[n++] = s_tasks[i].id;
        }
    }
    int q = queue_find(group_id);
    if (q >= 0) {
        queue_remove_at(q);
    }
    for (int i = 0; i < n; i++) {
        task_delete_locked(ids[i]);
    }
    task_unlock();
    task_flush_pending();

    arb_unfreeze_all();
    return ESP_OK;
}

/**
 * @brief 旧任务反推成一份建任务请求（改任务时当底子）。
 */
static void old_task_to_req(const task_t *old, task_req_t *req)
{
    memset(req, 0, sizeof(*req));
    req->type = old->type;
    copy_text(req->title, sizeof(req->title), old->title);
    copy_text(req->source, sizeof(req->source), old->source);
    req->act = old->action;
    req->cond = old->cond;
    req->step_count = old->step_count;
    memcpy(req->steps, old->steps, sizeof(req->steps));

    /* 「每天几点」用 -1 表示「不用」—— 0 是合法的「每天 0 点」 */
    req->daily_hour = -1;
    req->daily_min = -1;
    if (old->daily_hour != 0xFF) {
        req->daily_hour = old->daily_hour;
        req->daily_min = old->daily_min;
        /* 「只此一次」的任务周期是 0 —— 反推时必须把它带回来 */
        req->once = (old->period_sec <= 0) ? 1 : 0;
        /* 推迟几天也得带回来 */
        req->day_offset = old->day_offset;
    } else {
        req->keep_due_at = old->due_at;
    }
    /* 重复间隔：period_sec = 间隔 × 60；每天一次是 86400，不算重复间隔 */
    if (old->period_sec > 0 && old->period_sec != 86400) {
        req->repeat_minutes = old->period_sec / 60;
    }
}

/**
 * @brief 改一个需求（**调用方持有锁**）。
 */
static esp_err_t task_modify_group_locked(uint32_t group_id, const task_modify_t *mod,
                                           char *reason, size_t reason_len,
                                           char *conflict, size_t conflict_len)
{
    /* 老需求在队列里的位置 —— 改完之后新需求要放回这儿 */
    int idx = queue_find(group_id);
    if (idx < 0) {
        say(reason, reason_len, "任务栏里没有这一条");
        return ESP_ERR_NOT_FOUND;
    }
    if (s_queue[idx].task_count == 0) {
        say(reason, reason_len, "这一条底下没有规则，改不了");
        return ESP_ERR_INVALID_STATE;
    }

    /* 组里的第一条规则撑着这条需求的定义 */
    uint32_t first_id = s_queue[idx].task_ids[0];
    const task_t *old = NULL;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id == first_id) {
            old = &s_tasks[i];
            break;
        }
    }
    if (old == NULL) {
        say(reason, reason_len, "这一条的需求找不到了");
        return ESP_ERR_NOT_FOUND;
    }
    /* 正在跑的流程任务不给改 —— 它正站在某一步的中间 */
    if (old->state == TASK_ST_RUNNING) {
        say(reason, reason_len, "任务正在执行中，等它跑完再改");
        return ESP_ERR_INVALID_STATE;
    }

    /* 老内容当底子，模型给的盖上去 */
    task_req_t req;
    old_task_to_req(old, &req);

    if (mod->has_kind) {
        req.type = mod->type;
    }
    if (mod->has_title) {
        copy_text(req.title, sizeof(req.title), mod->title);
    }
    if (mod->has_source) {
        copy_text(req.source, sizeof(req.source), mod->source);
    }
    if (mod->has_delay) {
        req.delay_minutes = mod->delay_minutes;
        req.daily_hour = -1;
        req.daily_min = -1;
        req.keep_due_at = 0;
    }
    if (mod->has_daily) {
        req.daily_hour = mod->daily_hour;
        req.daily_min = mod->daily_min;
        req.delay_minutes = 0;
        req.keep_due_at = 0;
    }
    if (mod->has_once) {
        req.once = mod->once;
    }
    if (mod->has_days) {
        req.day_offset = mod->day_offset;
    }
    if (mod->has_repeat) {
        req.repeat_minutes = mod->repeat_minutes;
    }
    if (mod->has_cond) {
        req.cond = mod->cond;
    }
    if (mod->has_act) {
        req.act = mod->act;
    }
    if (mod->has_steps) {
        req.step_count = mod->step_count;
        memcpy(req.steps, mod->steps, sizeof(req.steps));
    }

    /* 类型变了，时间那几项得跟着清 —— 条件任务没有到期时刻这回事 */
    if (req.type == TASK_TYPE_COND) {
        req.delay_minutes = 0;
        req.repeat_minutes = 0;
        req.daily_hour = -1;
        req.daily_min = -1;
        req.keep_due_at = 0;
    }

    /* 判定：判不过就啥也不动 —— 旧需求原样留在原位 */
    char why[96];
    if (task_check(&req, why, sizeof(why)) != ESP_OK) {
        say(reason, reason_len, "%s", why);
        return ESP_ERR_INVALID_ARG;
    }

    /* 位置号继承旧的 —— 这就是「改了还是第几条」的关键 */
    uint32_t pos = s_queue[idx].pos;

    /* ① 先把新规则建出来。建不出来就到此为止，旧需求一根汗毛都没动 */
    uint32_t new_gid = task_group_alloc();
    req.group_id = new_gid;
    uint32_t new_rule = 0;
    esp_err_t err = add_rule(&req, new_gid, pos, &new_rule);
    if (err != ESP_OK) {
        say(reason, reason_len, "新任务建不出来（表满了？），这条还是原来那条");
        return err;
    }

    /* ② 撤掉旧需求（卡片 + 它挂着的规则） */
    uint32_t old_ids[TASK_RULES_PER_GROUP_MAX];
    int n = s_queue[idx].task_count;
    memcpy(old_ids, s_queue[idx].task_ids, sizeof(old_ids));
    queue_remove_at(idx);
    for (int i = 0; i < n; i++) {
        task_delete_locked(old_ids[i]);
    }

    /* ③ 新卡片插回原来的位置 —— 任务栏里第几条没变 */
    task_card_t card;
    memset(&card, 0, sizeof(card));
    card.group_id = new_gid;
    card.pos = pos;
    copy_text(card.title, sizeof(card.title), req.title);
    copy_text(card.source, sizeof(card.source), req.source);
    card.task_ids[card.task_count++] = new_rule;
    queue_insert_at(idx, &card);

    /* 冲突处理：改过的任务算「新说的」 */
    if (conflict != NULL && conflict_len > 0 && s_count > 0) {
        resolve_conflicts_locked(&s_tasks[s_count - 1], conflict, conflict_len);
    }
    return ESP_OK;
}

esp_err_t task_modify_group(uint32_t group_id, const task_modify_t *mod,
                             char *reason, size_t reason_len)
{
    if (mod == NULL) {
        say(reason, reason_len, "改任务的参数是空的");
        return ESP_ERR_INVALID_ARG;
    }

    char conflict[384] = { 0 };

    task_lock();
    esp_err_t err = task_modify_group_locked(group_id, mod, reason, reason_len,
                                              conflict, sizeof(conflict));
    task_unlock();
    task_flush_pending();

    arb_unfreeze_all();

    if (conflict[0] != '\0') {
        task_notify(conflict);
    }
    return err;
}

/** 暂停 / 恢复一条任务。 */
esp_err_t task_set_paused(uint32_t id, bool paused)
{
    task_lock();
    task_t *t = task_find_locked(id);
    if (t == NULL) {
        task_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    /* 正在执行的流程暂停不了 —— 它正站在某一步的中间 */
    if (t->state == TASK_ST_RUNNING) {
        task_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    t->state = paused ? TASK_ST_PAUSED : TASK_ST_PENDING;
    task_mark_save(id);
    task_unlock();
    task_flush_pending();
    return ESP_OK;
}

/** 暂停 / 恢复一个需求组里的全部任务。 */
esp_err_t task_set_group_paused(uint32_t group_id, bool paused)
{
    uint32_t ids[TASK_RULES_PER_GROUP_MAX];
    int n = 0;

    task_lock();
    for (int i = 0; i < s_count && n < TASK_RULES_PER_GROUP_MAX; i++) {
        if (s_tasks[i].group_id == group_id) {
            ids[n++] = s_tasks[i].id;
        }
    }
    for (int i = 0; i < n; i++) {
        task_t *t = task_find_locked(ids[i]);
        if (t == NULL || t->state == TASK_ST_RUNNING) {
            continue;
        }
        t->state = paused ? TASK_ST_PAUSED : TASK_ST_PENDING;
        task_mark_save(ids[i]);
    }
    task_unlock();
    task_flush_pending();
    return ESP_OK;
}

/**
 * @brief 用户手动改了某个资源：把会把它改回去的**需求整条**暂停。
 */
esp_err_t task_pause_opposed(uint8_t res, uint8_t value,
                             int *out_paused, char *out_text, size_t out_len)
{
    if (out_paused != NULL) {
        *out_paused = 0;
    }
    if (out_text != NULL && out_len > 0) {
        out_text[0] = '\0';
    }
    if (res >= ARB_RES_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t gids[TASK_GROUP_MAX];
    int n = 0;

    task_lock();
    for (int i = 0; i < s_count && n < TASK_GROUP_MAX; i++) {
        const task_t *t = &s_tasks[i];
        if (t->state == TASK_ST_PAUSED) {
            continue;
        }
        if (!arb_task_opposes(t, res, value)) {
            continue;
        }
        /* 一条需求只算一次 */
        bool seen = false;
        for (int k = 0; k < n; k++) {
            if (gids[k] == t->group_id) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            gids[n++] = t->group_id;
        }
    }
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].group_id != gids[i] || s_tasks[j].state == TASK_ST_RUNNING) {
                continue;
            }
            s_tasks[j].state = TASK_ST_PAUSED;
            task_mark_save(s_tasks[j].id);
        }
    }
    task_unlock();
    task_flush_pending();

    if (out_paused != NULL) {
        *out_paused = n;
    }
    if (out_text != NULL && out_len > 0 && n > 0) {
        say(out_text, out_len, "已暂停 %d 条会把它改回去的任务", n);
    }
    return ESP_OK;
}

/**
 * @brief 只读判断：现在把某个资源设成 value，会不会被条件任务立刻改回去。
 */
bool task_override_owner(uint8_t res, uint8_t value, float temp, bool temp_ok,
                         char *out_title, size_t out_len)
{
    if (out_title != NULL && out_len > 0) {
        out_title[0] = '\0';
    }
    if (res >= ARB_RES_COUNT) {
        return false;
    }

    task_lock();
    bool blocked = false;
    for (int i = 0; i < s_count && !blocked; i++) {
        const task_t *t = &s_tasks[i];
        /* 只看条件任务：它在条件成立期间每一轮都参与仲裁 */
        if (t->type != TASK_TYPE_COND || t->state == TASK_ST_PAUSED) {
            continue;
        }
        if (!arb_task_opposes(t, res, value)) {
            continue;
        }
        /* 条件当前成立吗？读数无效就判不了 —— 不猜 */
        if (t->cond.src == COND_SRC_NONE) {
            continue;
        }
        float cur = 0.0f;
        if (!task_cond_read(t->cond.src, &cur)) {
            continue;
        }
        bool hit = t->cond.above ? (cur > t->cond.thr) : (cur < t->cond.thr);
        if (!hit) {
            continue;
        }
        blocked = true;
        if (out_title != NULL && out_len > 0) {
            copy_text(out_title, out_len, t->title);
        }
    }
    task_unlock();
    (void)temp;
    (void)temp_ok;
    return blocked;
}

/** 清空整个任务栏。 */
void task_clear_all(int *out_groups, int *out_rules){
    task_lock();
    int groups = s_queue_count;
    int rules = s_count;
    for (int i = 0; i < s_count; i++) {
        task_mark_remove(s_tasks[i].id);
    }
    s_count = 0;
    s_queue_count = 0;
    task_unlock();
    task_flush_pending();

    arb_unfreeze_all();

    if (out_groups != NULL) {
        *out_groups = groups;
    }
    if (out_rules != NULL) {
        *out_rules = rules;
    }
}

/**
 * @brief 恢复出厂：清空任务表（含 NVS）。
 */
esp_err_t task_factory_reset(void)
{
    task_lock();
    s_count = 0;
    s_queue_count = 0;
    s_pend_save_count = 0;
    s_pend_remove_count = 0;
    task_unlock();

    arb_unfreeze_all();
    return task_store_erase_all();
}

/* ---------------------------------------------------------------- 查询 */

task_t *task_slot(int index)
{
    if (index < 0 || index >= s_count) {
        return NULL;
    }
    return &s_tasks[index];
}

int task_slot_count(void)
{
    return s_count;
}

int task_count(void)
{
    return s_count;
}

esp_err_t task_get_at(int index, task_t *out)
{
    if (out == NULL || index < 0 || index >= s_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = s_tasks[index];
    return ESP_OK;
}

esp_err_t task_get(uint32_t id, task_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    task_lock();
    const task_t *t = task_find_locked(id);
    if (t == NULL) {
        task_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    *out = *t;
    task_unlock();
    return ESP_OK;
}

int task_list(task_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }
    task_lock();
    int n = (s_count < max) ? s_count : max;
    for (int i = 0; i < n; i++) {
        out[i] = s_tasks[i];
    }
    task_unlock();
    return n;
}

bool task_snapshot(uint32_t id, task_t *out)
{
    if (out == NULL) {
        return false;
    }
    task_lock();
    const task_t *t = task_find_locked(id);
    if (t == NULL) {
        task_unlock();
        return false;
    }
    *out = *t;
    task_unlock();
    return true;
}

bool task_title_of(uint32_t id, char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return false;
    }
    task_lock();
    const task_t *t = task_find_locked(id);
    if (t == NULL) {
        task_unlock();
        return false;
    }
    copy_text(out, len, t->title);
    task_unlock();
    return true;
}

void task_commit(uint32_t id)
{
    task_mark_save(id);
}

task_t *task_table(int *max)
{
    if (max != NULL) {
        *max = TASK_MAX;
    }
    return s_tasks;
}

void task_loaded(int count)
{
    s_count = (count > TASK_MAX) ? TASK_MAX : count;
    /* 下一个编号要接着表里最大的走 */
    uint32_t max_id = 0;
    uint32_t max_group = 0;
    for (int i = 0; i < s_count; i++) {
        if (s_tasks[i].id > max_id) {
            max_id = s_tasks[i].id;
        }
        if (s_tasks[i].group_id > max_group) {
            max_group = s_tasks[i].group_id;
        }
    }
    s_next_id = max_id + 1;
    s_next_group = max_group + 1;
}

/**
 * @brief 从加载好的规则表重建任务栏队列。
 *
 * 队列本身**不落盘** —— 卡片只是「规则按需求分组后的视图」，
 * 重启后按位置号重新排一遍就出来了。
 */
void task_rebuild_queue(const task_t *loaded, int count)
{
    s_queue_count = 0;

    /* 按位置号从大到小排 —— 位置号大的靠前 */
    int order[TASK_MAX];
    for (int i = 0; i < count && i < TASK_MAX; i++) {
        order[i] = i;
    }
    for (int i = 1; i < count && i < TASK_MAX; i++) {
        int key = order[i];
        int j = i - 1;
        while (j >= 0 && loaded[order[j]].pos < loaded[key].pos) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }

    for (int k = 0; k < count && k < TASK_MAX; k++) {
        const task_t *t = &loaded[order[k]];

        /* 这组已经有卡片了？挂上去 */
        int q = queue_find(t->group_id);
        if (q >= 0) {
            if (s_queue[q].task_count < TASK_RULES_PER_GROUP_MAX) {
                s_queue[q].task_ids[s_queue[q].task_count++] = t->id;
            }
            continue;
        }

        /* 新卡片 */
        if (s_queue_count >= TASK_GROUP_MAX) {
            break; /* 任务栏满了 */
        }
        task_card_t card;
        memset(&card, 0, sizeof(card));
        card.group_id = t->group_id;
        card.pos = t->pos;
        copy_text(card.title, sizeof(card.title), t->title);
        copy_text(card.source, sizeof(card.source), t->source);
        card.task_ids[card.task_count++] = t->id;
        s_queue[s_queue_count++] = card;
    }

    /* 位置号要接着最大的走，新建的需求才排在最前面 */
    uint32_t max_pos = 0;
    for (int i = 0; i < s_queue_count; i++) {
        if (s_queue[i].pos > max_pos) {
            max_pos = s_queue[i].pos;
        }
    }
    if (s_next_pos <= max_pos) {
        s_next_pos = max_pos + 1;
    }
}

/* ---------------------------------------------------------------- 需求组 */

esp_err_t task_group_at(int index, task_group_t *out)
{
    if (out == NULL || index < 0 || index >= s_queue_count) {
        return ESP_ERR_INVALID_ARG;
    }
    const task_card_t *card = &s_queue[index];
    memset(out, 0, sizeof(*out));
    out->group_id = card->group_id;
    out->task_count = card->task_count;
    copy_text(out->title, sizeof(out->title), card->title);
    copy_text(out->source, sizeof(out->source), card->source);
    for (int i = 0; i < card->task_count; i++) {
        out->task_ids[i] = card->task_ids[i];
        const task_t *t = NULL;
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id == card->task_ids[i]) {
                t = &s_tasks[j];
                break;
            }
        }
        if (t != NULL) {
            out->type_mask |= (uint8_t)(1u << t->type);
            out->state_mask |= (uint8_t)(1u << t->state);
        }
    }
    return ESP_OK;
}

int task_group_count(void)
{
    return s_queue_count;
}

int task_group_seq_of(uint32_t group_id)
{
    int idx = queue_find(group_id);
    return (idx < 0) ? 0 : idx + 1;
}

esp_err_t task_group_id_at(int seq, uint32_t *out_gid)
{
    if (out_gid == NULL || seq < 1 || seq > s_queue_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_gid = s_queue[seq - 1].group_id;
    return ESP_OK;
}

/* ---------------------------------------------------------------- 冲突 */

/** 某个需求组是不是暂停着。 */
static bool group_paused(int idx)
{
    if (idx < 0 || idx >= s_queue_count) {
        return false;
    }
    for (int i = 0; i < s_queue[idx].task_count; i++) {
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id == s_queue[idx].task_ids[i] &&
                s_tasks[j].state == TASK_ST_PAUSED) {
                return true;
            }
        }
    }
    return false;
}

/** 两个需求组之间有没有打架。 */
static bool groups_oppose(int ia, int ib, uint8_t *out_res)
{
    for (int i = 0; i < s_queue[ia].task_count; i++) {
        const task_t *ta = NULL;
        for (int j = 0; j < s_count; j++) {
            if (s_tasks[j].id == s_queue[ia].task_ids[i]) {
                ta = &s_tasks[j];
                break;
            }
        }
        if (ta == NULL) {
            continue;
        }
        for (int k = 0; k < s_queue[ib].task_count; k++) {
            const task_t *tb = NULL;
            for (int j = 0; j < s_count; j++) {
                if (s_tasks[j].id == s_queue[ib].task_ids[k]) {
                    tb = &s_tasks[j];
                    break;
                }
            }
            if (tb == NULL) {
                continue;
            }
            if (arb_tasks_oppose_res(ta, tb, out_res)) {
                return true;
            }
        }
    }
    return false;
}

bool task_has_conflict(void)
{
    int a[TASK_GROUP_MAX * TASK_GROUP_MAX];
    int b[TASK_GROUP_MAX * TASK_GROUP_MAX];
    return task_conflict_pairs(a, b, TASK_GROUP_MAX * TASK_GROUP_MAX) > 0;
}

int task_conflict_pairs(int *out_a, int *out_b, int max_pairs)
{
    int found = 0;
    for (int i = 0; i < s_queue_count && found < max_pairs; i++) {
        if (group_paused(i)) {
            continue; /* 用户都让它让位了，不用再红 */
        }
        for (int j = i + 1; j < s_queue_count && found < max_pairs; j++) {
            if (group_paused(j)) {
                continue;
            }
            if (!groups_oppose(i, j, NULL)) {
                continue;
            }
            if (out_a != NULL) {
                out_a[found] = i + 1;
            }
            if (out_b != NULL) {
                out_b[found] = j + 1;
            }
            found++;
        }
    }
    return found;
}

int task_conflict_report(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    size_t used = 0;
    int found = 0;

    for (int i = 0; i < s_queue_count; i++) {
        if (group_paused(i)) {
            continue;
        }
        for (int j = i + 1; j < s_queue_count; j++) {
            if (group_paused(j)) {
                continue;
            }
            uint8_t res = 0;
            if (!groups_oppose(i, j, &res)) {
                continue;
            }
            char one[192];
            say(one, sizeof(one), "注意：「%s」和「%s」都要动%s，冲突了。\n",
                s_queue[i].title, s_queue[j].title, arb_res_name(res));
            if (used + strlen(one) >= len) {
                return found;
            }
            int n = snprintf(out + used, len - used, "%s", one);
            if (n <= 0) {
                return found;
            }
            used += (size_t)n;
            found++;
        }
    }
    if (found > 0 && used + 20 < len) {
        snprintf(out + used, len - used, "删掉或暂停其中一个就行。\n");
    }
    return found;
}

/* ---------------------------------------------------------------- 到期 */

/**
 * @brief 到点核对：**年月日时分秒都对上了**才算到点。
 */
bool task_due_matched(const task_t *t, int64_t now, int64_t *out_diff)
{
    if (out_diff != NULL) {
        *out_diff = 0;
    }
    if (t == NULL || now < 0) {
        return false; /* 还没校时 */
    }
    int64_t diff = now - t->due_at;
    if (out_diff != NULL) {
        *out_diff = diff;
    }
    if (diff < 0) {
        return false; /* 还没到点 */
    }
    if (diff > TASK_DUE_GRACE_SEC) {
        return false; /* 迟了太久 —— 不是「匹配」 */
    }
    /* 同一天吗？（本地时区） */
    int64_t local_now = now + TASK_TZ_OFFSET_SEC;
    int64_t local_due = t->due_at + TASK_TZ_OFFSET_SEC;
    return (local_now / 86400) == (local_due / 86400);
}

/**
 * @brief 排下一次到期时刻。
 */
int64_t task_next_due(const task_t *t, int64_t now)
{
    if (t == NULL) {
        return 0;
    }
    if (t->daily_hour != 0xFF && t->period_sec > 0) {
        return task_next_daily(now, t->daily_hour, t->daily_min);
    }
    return now + t->period_sec;
}

/* ---------------------------------------------------------------- 通知 */

void task_notify(const char *text)
{
    if (text == NULL || text[0] == '\0' || s_notify_cb == NULL) {
        return;
    }
    s_notify_cb(text, s_notify_ctx);
}

void task_set_notify_cb(task_notify_cb_t cb, void *ctx)
{
    s_notify_cb = cb;
    s_notify_ctx = ctx;
}

void task_set_now_cb(task_now_cb_t cb)
{
    s_now_cb = cb;
}

/**
 * @brief 拼一条「冲突了，谁说了算，输的那条怎么办」的提示。
 */
void task_conflict_text(const char *loser, const char *winner, uint8_t res, bool dropped,
                        char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return;
    }
    say(out, out_len, "注意：「%s」和「%s」都要动%s。%s",
        loser ? loser : "", winner ? winner : "", arb_res_name(res),
        dropped ? "刚说的那条算数，老的那条已经删掉了。"
                : "刚说的那条算数，老的那条留着但这轮让位。");
}

/* ---------------------------------------------------------------- 名称 */

const char *task_type_name(uint8_t type)
{
    switch ((task_type_t)type) {
    case TASK_TYPE_TIMER: return "定时";
    case TASK_TYPE_COND:  return "条件";
    case TASK_TYPE_FLOW:  return "流程";
    default:              return "未知";
    }
}

const char *task_state_name(uint8_t state)
{
    switch ((task_state_t)state) {
    case TASK_ST_PENDING: return "待执行";
    case TASK_ST_RUNNING: return "执行中";
    case TASK_ST_DONE:    return "已完成";
    case TASK_ST_FAILED:  return "失败";
    case TASK_ST_PAUSED:  return "已暂停";
    default:              return "未知";
    }
}

const char *task_act_name(uint8_t act)
{
    switch ((task_act_t)act) {
    case TASK_ACT_ZONE:   return "接管继电器";
    case TASK_ACT_POWER:  return "整机开关";
    case TASK_ACT_TARGET: return "改目标温度";
    case TASK_ACT_MODE:   return "切模式";
    case TASK_ACT_REMIND: return "提醒";
    default:              return "未知";
    }
}

const char *task_act_kind(uint8_t act)
{
    switch ((task_act_t)act) {
    case TASK_ACT_ZONE:   return "zone";
    case TASK_ACT_POWER:  return "power";
    case TASK_ACT_TARGET: return "target";
    case TASK_ACT_MODE:   return "mode";
    case TASK_ACT_REMIND: return "remind";
    default:              return "unknown";
    }
}

const char *task_cond_src_name(uint8_t src)
{
    switch ((cond_src_t)src) {
    case COND_SRC_ZONE1:    return "温室1温度";
    case COND_SRC_ZONE2:    return "温室2温度";
    case COND_SRC_ZONE3:    return "温室3温度";
    case COND_SRC_ZONE4:    return "温室4温度";
    case COND_SRC_ZONE5:    return "温室5温度";
    case COND_SRC_ZONE6:    return "温室6温度";
    case COND_SRC_ENV_TEMP: return "环境温度";
    case COND_SRC_ENV_HUMI: return "环境湿度";
    default:                return "";
    }
}


