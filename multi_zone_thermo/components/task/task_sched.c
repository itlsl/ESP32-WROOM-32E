/**
 * @file task_sched.c
 * @brief 任务调度器：每秒扫一遍任务表，**仲裁之后**才动硬件。
 *
 * 为什么分五段（收集 → 仲裁 → 执行 → 落状态 → 落盘+通知）：
 *
 * 以前是「边扫边执行」—— 扫到一条到点的任务就立刻动它。两条任务同时要动
 * 同一路继电器时，谁后被扫到谁赢，而「谁后被扫到」取决于任务在表里的位置。
 * 删一条、重启一次，行为可能就变了。用户看到的是「有时候开有时候关」。
 *
 * 现在改成：
 *   1. **收集**（持锁）：这一秒里所有到期的任务，各带一个「我要动哪些资源、
 *      动成什么值」的意图（arb_intent_t）。收集阶段**不改任务的状态** ——
 *      改了还不知道谁赢，是输是赢就糊了。
 *   2. **仲裁**（不持锁，纯逻辑）：同一资源上的多个意图，按固定规则挑赢家。
 *   3. **执行**（不持锁）：只执行赢家。真正动硬件、往会话里发通知都在这里。
 *   4. **落状态**（持锁）：赢家才推进任务状态；输家按类型分别处理。
 *   5. **落盘 + 发通知**（不持锁）。
 *
 * **所有写硬件的动作都走 `zone_ctrl`**，绝不直连 `relay` ——
 * `zone_ctrl` 是温控的唯一真源，直写继电器会被它下一秒覆盖掉。
 *
 * 通知为什么不在收集阶段发：通知回调会去拿会话线程的锁，而会话线程建提示词时
 * 又会拿任务表的锁 —— ABBA 死锁。所以收集阶段只把要发的通知记下来，
 * 出了锁再发。
 */
#include "task_internal.h"

#include <stdio.h>
#include <string.h>

#include "arb.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "scheduler.h"
#include "sht4x.h"
#include "zone_ctrl.h"

static const char *TAG = "task_sched";

/** 扫描周期（毫秒）。 */
#define TICK_PERIOD_MS 1000

/**
 * @brief 调度任务栈。
 *
 * **别调到 2048。** 调度线程会写 NVS（任务状态改了要落盘），
 * 而 NVS 提交会进 flash 驱动，那条路径本身就要 2KB 左右的栈。
 * 源项目实测：2048 字节的栈在写 NVS 时溢出（差 28 字节），
 * 设备每 30 秒崩一次重启 —— 表现为「WiFi 老掉线、屏幕一直闪」。
 */
#define SCHED_STACK 4096

/** 调度任务优先级：比会话任务（5）低 —— 调度再忙也饿不死模型。 */
#define SCHED_PRIO 3

/**
 * @brief 同一个资源上的冲突提示，最多多久报一次。
 *
 * 两条任务抢同一路继电器时，这一轮会一直抢下去（每秒一轮）——
 * 不限速的话日志和会话里全是同一条消息。
 */
#define CONFLICT_NOTICE_SEC 60

/* ---------------------------------------------------------------- 待发通知 */

/** 要发的通知是哪一种。 */
typedef enum {
    NOTE_MISSED = 0, /**< 错过了执行时间 */
    NOTE_DONE,        /**< 一次性任务做完了 */
    NOTE_CONFLICT,    /**< 冲突，输的那条被删了 */
    NOTE_CONFLICT_KEEP, /**< 冲突，输的那条留着让位 */
} note_kind_t;

/** 一条待发通知。**只存标题，不存整句** —— 整句要 380+ 字节，标题 48 够了。 */
typedef struct {
    uint8_t kind;     /**< note_kind_t */
    uint8_t res;      /**< 撞的是哪个输出 */
    char title[TASK_TITLE_MAX];  /**< 输的那条 */
    char title2[TASK_TITLE_MAX]; /**< 赢的那条 */
} note_t;

/** 一轮最多攒几条通知（超了就丢最旧的，并打日志）。 */
#define NOTE_MAX 6

/** 通知正文的最长字节数。 */
#define NOTE_TEXT_MAX 384

static note_t s_notes[NOTE_MAX];
static int s_note_head;
static int s_note_count;

/** 攒一条通知。 */
static void note_push(uint8_t kind, const char *title)
{
    if (s_note_count >= NOTE_MAX) {
        /* 满了：丢掉最旧的一条，别把后来的也挤掉 */
        s_note_head = (s_note_head + 1) % NOTE_MAX;
        s_note_count--;
        ESP_LOGW(TAG, "待发通知攒满了，丢掉最旧的一条");
    }
    note_t *n = &s_notes[(s_note_head + s_note_count) % NOTE_MAX];
    n->kind = kind;
    n->res = 0;
    n->title2[0] = '\0';
    snprintf(n->title, sizeof(n->title), "%s", title ? title : "");
    s_note_count++;
}

/** 攒一条「冲突了」的提示。 */
static void note_push_conflict(const char *loser, const char *winner, uint8_t res, bool dropped)
{
    if (s_note_count >= NOTE_MAX) {
        s_note_head = (s_note_head + 1) % NOTE_MAX;
        s_note_count--;
    }
    note_t *n = &s_notes[(s_note_head + s_note_count) % NOTE_MAX];
    n->kind = dropped ? NOTE_CONFLICT : NOTE_CONFLICT_KEEP;
    n->res = res;
    snprintf(n->title, sizeof(n->title), "%s", loser ? loser : "");
    snprintf(n->title2, sizeof(n->title2), "%s", winner ? winner : "");
    s_note_count++;
}

/** 把攒着的通知送出去（**必须在没拿任务表锁的时候调**）。 */
static void note_flush(void)
{
    for (int i = 0; i < s_note_count; i++) {
        note_t *n = &s_notes[(s_note_head + i) % NOTE_MAX];
        char line[NOTE_TEXT_MAX];
        switch (n->kind) {
        case NOTE_MISSED:
            snprintf(line, sizeof(line), "注意：任务「%s」错过了执行时间", n->title);
            break;
        case NOTE_DONE:
            snprintf(line, sizeof(line), "任务「%s」已执行完", n->title);
            break;
        case NOTE_CONFLICT:
        case NOTE_CONFLICT_KEEP:
            task_conflict_text(n->title, n->title2, n->res, n->kind == NOTE_CONFLICT,
                               line, sizeof(line));
            break;
        default:
            line[0] = '\0';
            break;
        }
        if (line[0] != '\0') {
            ESP_LOGI(TAG, "%s", line);
            task_notify(line);
        }
    }
    s_note_head = 0;
    s_note_count = 0;
}

/* ---------------------------------------------------------------- 本轮待办 */

/** 一条任务的这一轮结果。 */
typedef enum {
    PEND_NONE = 0, /**< 还没定 */
    PEND_WON,      /**< 抢到了，硬件动作执行了 */
    PEND_LOST      /**< 没抢到，硬件动作没执行 */
} pend_outcome_t;

/**
 * @brief 本轮一个任务的「待办」：它想做什么、赢了输了分别怎么推进状态。
 */
typedef struct {
    uint32_t task_id;    /**< 谁的待办 */
    uint8_t type;        /**< task_type_t */
    uint8_t outcome;     /**< pend_outcome_t */
    int64_t next_due_at; /**< 定时任务：下一次到期时刻（已算好） */
    uint8_t next_state;  /**< 定时任务：跑完之后的新状态 */
    uint8_t once;        /**< 1 = 一次性任务 */
    uint8_t finished;    /**< 流程任务整个走完了 */
} pending_t;

/** 一轮最多收几个待办。 */
#define PEND_MAX CONFIG_MZT_TASK_MAX

static pending_t s_pending[PEND_MAX];
static int s_pending_count;

/** 调度轮数（每秒 +1），用来给冲突提示限速。 */
static uint32_t s_round;

/** 每个资源上次报冲突是第几轮。 */
static uint32_t s_last_notice[ARB_RES_COUNT];

/* ---------------------------------------------------------------- 条件源 */

/** 这个条件源的阈值单位是℃还是 %RH。 */
bool task_cond_is_humidity(uint8_t src)
{
    return src == COND_SRC_ENV_HUMI;
}

/**
 * @brief 读一个条件源的当前值。
 *
 * 读不到就返回 false，**不猜、不当作 0** ——
 * 条件任务在读数无效时本轮不参与仲裁，比拿 0 去比阈值靠谱得多。
 */
bool task_cond_read(uint8_t src, float *out)
{
    if (out == NULL) {
        return false;
    }
    if (src >= COND_SRC_ZONE1 && src <= COND_SRC_ZONE6) {
        int idx = src - COND_SRC_ZONE1;
        const zone_ctrl_state_t *z = zone_ctrl_get(idx);
        if (z == NULL || z->current < ZONE_TEMP_INVALID) {
            return false; /* 传感器没接 / 读数无效 */
        }
        *out = z->current;
        return true;
    }
    if (src == COND_SRC_ENV_TEMP) {
        float t = 0.0f;
        if (!sht4x_get_latest(&t, NULL)) {
            return false;
        }
        *out = t;
        return true;
    }
    if (src == COND_SRC_ENV_HUMI) {
        float rh = 0.0f;
        if (!sht4x_get_latest(NULL, &rh)) {
            return false;
        }
        *out = rh;
        return true;
    }
    return false;
}

/* ---------------------------------------------------------------- 资源值 */

/**
 * @brief 读一个资源的当前值（给仲裁做幂等判断）。
 *
 * 语义要和叶子的 value 一致：
 *   - 温室：0 交回自动 / 1 强制开 / 2 强制关（跟 zone_manual_t 对齐）
 *   - 电源：0/1；目标温度：整数℃；模式：模式码
 */
static uint8_t res_current_value(uint8_t res)
{
    switch (res) {
    case ARB_RES_ZONE1:
    case ARB_RES_ZONE2:
    case ARB_RES_ZONE3:
    case ARB_RES_ZONE4:
    case ARB_RES_ZONE5:
    case ARB_RES_ZONE6: {
        zone_manual_t m = zone_ctrl_get_manual(res - ARB_RES_ZONE1);
        if (m == ZONE_MANUAL_ON) {
            return 1;
        }
        if (m == ZONE_MANUAL_OFF) {
            return 2;
        }
        return 0;
    }
    case ARB_RES_POWER:
        return zone_ctrl_get_power() ? 1 : 0;
    case ARB_RES_TARGET:
        return (uint8_t)zone_ctrl_get_target();
    case ARB_RES_MODE:
        return (uint8_t)zone_ctrl_get_mode();
    default:
        return 0;
    }
}

/**
 * @brief 把一个动作的资源掩码与值推成一条意图。
 */
static void push_action_intents(uint32_t task_id, uint32_t group_id, int64_t due_at,
                                const task_action_t *a, uint8_t prio)
{
    if (a == NULL || a->act >= TASK_ACT_COUNT) {
        return;
    }
    uint16_t mask = 0;
    switch ((task_act_t)a->act) {
    case TASK_ACT_ZONE:
        if (a->zone == ZONE_CH_ALL) {
            mask = ARB_MASK_ZONE_ALL;
        } else if (a->zone >= 1 && a->zone <= 6) {
            mask = (uint16_t)(1u << (a->zone - 1));
        }
        break;
    case TASK_ACT_POWER:  mask = ARB_MASK_POWER;  break;
    case TASK_ACT_TARGET: mask = ARB_MASK_TARGET; break;
    case TASK_ACT_MODE:   mask = ARB_MASK_MODE;   break;
    default:
        return; /* 提醒不占资源 */
    }
    if (mask == 0) {
        return;
    }

    arb_intent_t in = {
        .task_id = task_id,
        .group_id = group_id,
        .due_at = due_at,
        .res_mask = mask,
        .value = (uint8_t)a->value,
        .prio = prio,
    };
    if (arb_push(&in) != 0) {
        ESP_LOGW(TAG, "意图表满了，任务 %u 的动作排不上队", (unsigned)task_id);
    }
}

/* ---------------------------------------------------------------- 收集 */

/** 次数还够吗。 */
static bool budget_left(const task_t *t)
{
    return t->max_runs == 0 || t->run_count < (uint32_t)t->max_runs;
}

/** 两次执行之间的最小间隔到了吗。 */
static bool gap_ok(const task_t *t, int64_t now)
{
    if (t->min_gap_sec <= 0 || t->last_run_at == 0) {
        return true;
    }
    return (now - t->last_run_at) >= t->min_gap_sec;
}

/** 记一条待办。 */
static void pend_add(uint32_t task_id, uint8_t type, uint8_t once, int64_t next_due_at,
                     uint8_t next_state)
{
    if (s_pending_count >= PEND_MAX) {
        return;
    }
    pending_t *p = &s_pending[s_pending_count++];
    memset(p, 0, sizeof(*p));
    p->task_id = task_id;
    p->type = type;
    p->once = once;
    p->next_due_at = next_due_at;
    p->next_state = next_state;
}

/**
 * @brief 定时任务：到点了就推意图。
 */
static void collect_timer(task_t *t, int64_t now)
{
    if (t->state != TASK_ST_PENDING) {
        return;
    }
    int64_t diff = 0;
    if (!task_due_matched(t, now, &diff)) {
        return;
    }
    if (!budget_left(t) || !gap_ok(t, now)) {
        return;
    }

    push_action_intents(t->id, t->group_id, t->due_at, &t->action, ARB_PRIO_MODEL);

    bool once = task_is_once(t);
    int64_t next_due = (!once && t->period_sec > 0) ? task_next_due(t, now) : 0;
    pend_add(t->id, TASK_TYPE_TIMER, once, next_due, TASK_ST_DONE);
}

/**
 * @brief 条件任务：条件持续满足就推意图。
 *
 * **条件成立期间每一轮都参与仲裁**，不做「做过一次就歇着」：
 * 歇着的话它不知道硬件被别的任务改了，赢家被删/暂停后醒不过来。
 * 每轮都参与 + 赢家幂等跳过 = 状态自然稳定。
 *
 * **条件断了自动交回自动**（本项目特有，源项目没有）：
 * 一条「温度高于 30℃ 就强制关掉 3 号」的任务，条件断了之后 3 号
 * 不能永远脱离温控 —— 那时候推一条「交回自动」的意图，让它回到温控手里。
 */
static void collect_cond(task_t *t, int64_t now)
{
    if (t->state != TASK_ST_PENDING) {
        return;
    }
    if (t->cond.src == COND_SRC_NONE) {
        return;
    }

    float cur = 0.0f;
    if (!task_cond_read(t->cond.src, &cur)) {
        return; /* 读数无效 —— 本轮不参与，不猜 */
    }

    bool hit = t->cond.above ? (cur > t->cond.thr) : (cur < t->cond.thr);

    if (!hit) {
        /* 条件断了：之前接管过的路交回自动 */
        if (t->cond_fired && t->action.act == TASK_ACT_ZONE && t->action.value != 0) {
            task_action_t back = t->action;
            back.value = 0; /* 交回自动 */
            push_action_intents(t->id, t->group_id, now, &back, ARB_PRIO_MODEL);
            ESP_LOGI(TAG, "任务 %u 的条件不再成立，把接管的路交回温控",
                     (unsigned)t->id);
        }
        t->cond_since = 0;
        t->cond_fired = 0;
        return;
    }

    /* 条件成立：连续满足够久才算数 */
    if (t->cond_since == 0) {
        t->cond_since = now;
        if (t->cond.hold_sec > 0) {
            return; /* 开始计时 */
        }
    }
    if (now - t->cond_since < t->cond.hold_sec) {
        return; /* 还没持续够 */
    }
    if (!budget_left(t) || !gap_ok(t, now)) {
        return;
    }

    push_action_intents(t->id, t->group_id, now, &t->action, ARB_PRIO_MODEL);
    pend_add(t->id, TASK_TYPE_COND, 0, 0, TASK_ST_PENDING);
}

/**
 * @brief 流程任务：按步骤推进。
 */
static void collect_flow(task_t *t, int64_t now)
{
    if (now < 0) {
        return; /* 没墙钟，流程不能跑 */
    }

    if (t->state == TASK_ST_PENDING) {
        if (t->due_at > now) {
            return; /* 还没到触发时刻 */
        }
        t->state = TASK_ST_RUNNING;
        t->cur_step = 0;
        t->due_at = now + t->steps[0].wait_sec;
        task_mark_save(t->id);
        return; /* 这一轮只启动，下一轮才执行第 0 步 */
    }
    if (t->state != TASK_ST_RUNNING) {
        return;
    }
    if (t->due_at > now) {
        return; /* 还没到这一步的时刻 */
    }
    if (t->cur_step >= t->step_count) {
        /* 走完了 */
        if (t->daily_hour != 0xFF) {
            t->state = TASK_ST_PENDING;
            t->cur_step = 0;
            t->due_at = task_next_daily(now, t->daily_hour, t->daily_min);
            task_mark_save(t->id);
        } else {
            t->state = TASK_ST_DONE;
            task_mark_save(t->id);
        }
        return;
    }

    const task_step_t *step = &t->steps[t->cur_step];
    if (step->cond.src != COND_SRC_NONE) {
        float cur = 0.0f;
        if (!task_cond_read(step->cond.src, &cur)) {
            return; /* 读不到，等下一轮 */
        }
        bool hit = step->cond.above ? (cur > step->cond.thr) : (cur < step->cond.thr);
        if (!hit) {
            return; /* 条件不满足：卡在这一步，不跳步 */
        }
    }

    push_action_intents(t->id, t->group_id, t->due_at, &step->act, ARB_PRIO_MODEL);
    /* 流程的 once 恒为 0 —— 一次性 = 「整串动作走完」，不是「执行了一步」 */
    pend_add(t->id, TASK_TYPE_FLOW, 0, 0, TASK_ST_PENDING);
}

/**
 * @brief 现有的 `scheduler` 定时表也推一条意图（优先级最低）。
 *
 * 那 8 条「到点开关整机」是阿里云物模型的下发，**比模型刚说的话老**。
 * 所以给它们优先级 0，模型任务优先级 1 —— 模型任务恒赢。
 *
 * 这里**不改 `scheduler` 一行代码**，只重复实现一遍「到点没到」的判据：
 * 它是整表覆盖下发的，动作只有「开关整机」一个。
 */
static void collect_scheduler_tasks(int64_t now)
{
    static int s_last_sec = -1;
    if (now < 0) {
        return;
    }
    int64_t local = now + TASK_TZ_OFFSET_SEC;
    int sec_of_day = (int)(local % 86400);
    if (sec_of_day == s_last_sec) {
        return; /* 这一秒已经处理过了 */
    }
    s_last_sec = sec_of_day;

    int hour = sec_of_day / 3600;
    int minute = (sec_of_day % 3600) / 60;
    int second = sec_of_day % 60;

    sched_task_t tasks[SCHED_MAX_TASKS];
    int n = scheduler_get_tasks(tasks, SCHED_MAX_TASKS);
    for (int i = 0; i < n; i++) {
        if (!tasks[i].enabled) {
            continue;
        }
        if (tasks[i].hour != hour || tasks[i].minute != minute || tasks[i].second != second) {
            continue;
        }
        /* 星期位：bit0=周日…bit6=周六 */
        int64_t local_day = local / 86400;
        int weekday = (int)((local_day + 4) % 7); /* 1970-01-01 是周四 */
        if (!(tasks[i].days & (1u << weekday))) {
            continue;
        }
        task_action_t a = { .act = TASK_ACT_POWER, .zone = 0, .value = tasks[i].on ? 1 : 0 };
        /* group_id 用 0：系统定时不参与「需求组」的排序，它恒输给模型任务 */
        push_action_intents(0, 0, now, &a, ARB_PRIO_SYSTEM);
        ESP_LOGI(TAG, "定时表命中：%02d:%02d:%02d 整机%s",
                 hour, minute, second, tasks[i].on ? "开机" : "关机");
    }
}

/* ---------------------------------------------------------------- 执行 */

/**
 * @brief 把仲裁结果落到硬件上。
 *
 * **一律走 `zone_ctrl`** —— 它是温控的唯一真源。
 * 直写 `relay` 会被温控判定下一秒覆盖掉。
 */
static void apply_decision(const arb_decision_t *d, int64_t now)
{
    char title[TASK_TITLE_MAX];
    if (!task_title_of(d->task_id, title, sizeof(title))) {
        snprintf(title, sizeof(title), "?");
    }

    switch (d->res) {
    case ARB_RES_ZONE1:
    case ARB_RES_ZONE2:
    case ARB_RES_ZONE3:
    case ARB_RES_ZONE4:
    case ARB_RES_ZONE5:
    case ARB_RES_ZONE6: {
        int idx = d->res - ARB_RES_ZONE1;
        zone_manual_t m = (d->value == 1) ? ZONE_MANUAL_ON :
                          (d->value == 2) ? ZONE_MANUAL_OFF : ZONE_MANUAL_AUTO;
        zone_ctrl_set_manual(idx, m);
        ESP_LOGI(TAG, "- 任务「%s」：温室%d %s", title, idx + 1,
                 m == ZONE_MANUAL_ON ? "强制加热" :
                 (m == ZONE_MANUAL_OFF ? "停止加热" : "交回温控"));
        break;
    }
    case ARB_RES_POWER:
        zone_ctrl_set_power(d->value != 0);
        ESP_LOGI(TAG, "- 任务「%s」：整机温控%s", title, d->value ? "开机" : "关机");
        break;
    case ARB_RES_TARGET:
        zone_ctrl_set_target((float)d->value);
        ESP_LOGI(TAG, "- 任务「%s」：目标温度改成 %d℃", title, (int)d->value);
        break;
    case ARB_RES_MODE:
        zone_ctrl_set_mode(d->value);
        ESP_LOGI(TAG, "- 任务「%s」：模式切到 %d", title, (int)d->value);
        break;
    default:
        return;
    }

    if (arb_record_write(d->res, d->value, now)) {
        char line[160];
        snprintf(line, sizeof(line),
                 "注意：%s 反复开关（%d 秒内 %d 次），已暂停写入，%d 秒后恢复",
                 arb_res_name(d->res), ARB_FLIP_WINDOW_SEC, ARB_FLIP_MAX, ARB_FREEZE_SEC);
        ESP_LOGW(TAG, "%s", line);
        task_notify(line);
    }
    arb_note_owner(d->res, d->group_id, now);
}

/* ---------------------------------------------------------------- 落状态 */

/**
 * @brief 赢家推进状态。
 */
static void apply_won(task_t *t, pending_t *p, int64_t now)
{
    t->run_count++;
    t->last_run_at = now;

    switch ((task_type_t)p->type) {
    case TASK_TYPE_TIMER:
        if (p->once) {
            return; /* 一次性任务：执行完就撤（撤的动作在阶段 4 里做） */
        }
        if (p->next_due_at > 0) {
            t->due_at = p->next_due_at;
        } else {
            t->state = p->next_state;
        }
        break;
    case TASK_TYPE_COND:
        t->cond_since = 0;
        t->cond_fired = 1; /* 这一轮做过了，条件断了才重新武装 */
        if (!budget_left(t)) {
            t->state = TASK_ST_DONE;
            task_mark_save(t->id);
        }
        /* 条件成立期间它每一轮都会赢一次（硬件已经是这个值，幂等跳过）。
         * 状态每轮都一样，所以**不落盘** —— 每轮都写 NVS 就是每秒烧一次
         * flash。只有真的用完了执行次数上限才落盘。 */
        return;
    case TASK_TYPE_FLOW:
        t->cur_step++;
        if (t->cur_step >= t->step_count) {
            /* 整串动作都做完了 —— 一次性流程这时才撤 */
            p->finished = 1;
            if (t->daily_hour != 0xFF) {
                /* 每天重跑一遍 */
                t->state = TASK_ST_PENDING;
                t->cur_step = 0;
                t->due_at = task_next_daily(now, t->daily_hour, t->daily_min);
            } else {
                t->state = TASK_ST_DONE;
            }
            task_mark_save(t->id);
            return;
        }
        t->due_at = now + t->steps[t->cur_step].wait_sec;
        break;
    default:
        break;
    }
    task_mark_save(t->id);
}

/**
 * @brief 输家退场。
 *
 * @return true = 这条任务要被删掉
 */
static bool apply_lost(task_t *t, const pending_t *p, int64_t now)
{
    /* 流程任务输了一步 → **卡在当前步等**，不删。
     * 流程还没走完，它有「下一步」；删了就等于中途夭折。 */
    if (p->type == TASK_TYPE_FLOW) {
        return false;
    }

    /* 输家是一次性任务就删（它没有下一次了），循环任务留着等下一轮。 */
    if (arb_drop_on_conflict(t)) {
        return true;
    }

    /* 留着的循环任务：定时任务把到期时刻往后排（这一轮作废，下一轮再来）——
     * 不重排的话它下一秒又会来撞，把赢家的动作 undo 掉。 */
    if (p->type == TASK_TYPE_TIMER) {
        if (p->next_due_at > 0) {
            t->due_at = p->next_due_at;
        } else {
            t->state = TASK_ST_DONE;
        }
        task_mark_save(t->id);
    }
    /* 条件任务让位：什么都不用改 —— 它下一轮还会来参与。
     * 状态没变，不落盘（每轮写 NVS 就是每秒烧一次 flash）。 */
    return false;
}

/* ---------------------------------------------------------------- 主循环 */

/**
 * @brief 调度线程的主体：每秒扫一遍。
 */
static void tick_task(void *arg)
{
    (void)arg;

    for (;;) {
        int64_t now = task_now();
        s_round++;

        arb_reset();
        s_pending_count = 0;

        /* ---- 阶段 1：收集（持锁，只动内存） ---- */
        task_lock();
        /* ⚠️ 从后往前扫：一次性任务执行完会被删（后面的元素前移），
           从前往后扫会漏掉紧挨着的那条。 */
        for (int i = task_slot_count() - 1; i >= 0; i--) {
            task_t *t = task_slot(i);
            if (t == NULL) {
                continue;
            }
            switch ((task_type_t)t->type) {
            case TASK_TYPE_TIMER: collect_timer(t, now); break;
            case TASK_TYPE_COND:  collect_cond(t, now);  break;
            case TASK_TYPE_FLOW:  collect_flow(t, now);  break;
            default: break;
            }
        }
        task_unlock();

        /* ---- 系统定时表：优先级最低，模型任务恒赢 ---- */
        collect_scheduler_tasks(now);

        /* ---- 阶段 2：仲裁（不持锁，纯计算） ---- */
        uint8_t cur[ARB_RES_COUNT];
        for (int r = 0; r < ARB_RES_COUNT; r++) {
            cur[r] = res_current_value((uint8_t)r);
        }
        arb_decision_t dec[ARB_RES_COUNT];
        arb_resolve(now, cur, dec);

        /* ---- 阶段 3：执行（不持锁，动硬件、发通知） ---- */
        for (int r = 0; r < ARB_RES_COUNT; r++) {
            if (!dec[r].apply) {
                continue;
            }
            apply_decision(&dec[r], now);
        }

        /* ---- 阶段 4：落状态（持锁） ---- */
        task_lock();
        /* 先把各资源的赢家标题拷到栈上（赢家可能马上被删） */
        char win_title[ARB_RES_COUNT][TASK_TITLE_MAX];
        for (int r = 0; r < ARB_RES_COUNT; r++) {
            win_title[r][0] = '\0';
            if (dec[r].task_id != 0) {
                task_title_of(dec[r].task_id, win_title[r], TASK_TITLE_MAX);
            }
        }
        for (int i = 0; i < s_pending_count; i++) {
            pending_t *p = &s_pending[i];
            task_t *t = NULL;
            for (int j = 0; j < task_slot_count(); j++) {
                if (task_slot(j)->id == p->task_id) {
                    t = task_slot(j);
                    break;
                }
            }
            if (t == NULL) {
                continue; /* 已经被 web 删了 */
            }

            uint8_t res = 0;
            uint32_t winner = 0;
            arb_result_t r = arb_task_result(p->task_id, dec, &res, &winner);
            p->outcome = (r == ARB_RESULT_LOST) ? PEND_LOST : PEND_WON;

            if (r == ARB_RESULT_WON || r == ARB_RESULT_SAME) {
                apply_won(t, p, now);
            } else if (r == ARB_RESULT_LOST) {
                bool drop = apply_lost(t, p, now);
                if (drop) {
                    char loser[TASK_TITLE_MAX];
                    snprintf(loser, sizeof(loser), "%s", t->title);
                    char win[TASK_TITLE_MAX];
                    snprintf(win, sizeof(win), "%s",
                             win_title[res][0] ? win_title[res] : "?");
                    note_push_conflict(loser, win, res, true);
                    task_delete_deferred(p->task_id);
                } else {
                    /* 输家留着让位：每秒会撞一次，必须限速 */
                    if (s_round - s_last_notice[res] >= CONFLICT_NOTICE_SEC) {
                        s_last_notice[res] = s_round;
                        char loser[TASK_TITLE_MAX];
                        snprintf(loser, sizeof(loser), "%s", t->title);
                        char win[TASK_TITLE_MAX];
                        snprintf(win, sizeof(win), "%s",
                                 win_title[res][0] ? win_title[res] : "?");
                        note_push_conflict(loser, win, res, false);
                    }
                }
            } else {
                p->outcome = PEND_NONE; /* 被熔断挡住，状态不推进 */
            }

            /* 一次性任务：赢了才撤 */
            if (r != ARB_RESULT_LOST && (p->once || p->finished)) {
                note_push(NOTE_DONE, t->title);
                task_delete_deferred(p->task_id);
            }
        }
        s_pending_count = 0;
        task_unlock();

        /* ---- 阶段 5：落盘 + 发通知（都不持锁） ---- */
        task_flush_pending();
        note_flush();

        if (s_round % 60 == 0) {
            ESP_LOGI(TAG, "调度正常，栈高水位 %u 字", (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }
        vTaskDelay(pdMS_TO_TICKS(TICK_PERIOD_MS));
    }
}

/* ---------------------------------------------------------------- 初始化 */

/**
 * @brief 从 NVS 恢复任务表，并重建任务栏队列。
 */
static void load_from_nvs(void)
{
    static task_t loaded[TASK_MAX];
    int count = 0;

    if (task_store_load(loaded, TASK_MAX, &count) != ESP_OK) {
        ESP_LOGI(TAG, "NVS 里没有任务，任务栏是空的");
        return;
    }

    task_lock();
    task_loaded(count);
    for (int i = 0; i < count; i++) {
        *task_slot(i) = loaded[i];
    }
    /* 重建任务栏队列（队列不落盘，按位置号重排） */
    task_rebuild_queue(loaded, count);
    task_unlock();

    ESP_LOGI(TAG, "任务表已恢复：%d 条规则，%d 张卡片", count, task_queue_count());
}

esp_err_t task_init(void)
{
    /* 锁是第一件事 —— 任何线程碰任务表之前都要有锁 */
    task_lock_init();

    load_from_nvs();

    BaseType_t ok = xTaskCreate(tick_task, "task_tick", SCHED_STACK, NULL, SCHED_PRIO, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "建调度任务失败（内存不够）");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "任务调度就绪：%d 条规则上限，%d 张卡片上限",
             TASK_MAX, TASK_GROUP_MAX);
    return ESP_OK;
}
