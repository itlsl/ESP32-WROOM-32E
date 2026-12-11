/**
 * @file arb.c
 * @brief 资源仲裁：多个任务抢同一个输出时的裁决规则。
 *
 * 与源项目（agent_terminal）的一个关键差别：**意图带资源掩码而不是单个资源**。
 * 源项目是「3 个资源」，一个动作要拆成多片叶子；这里有 9 个资源，
 * 拆开会到 36 片叶子，放在 6KB 的 httpd 栈上太险。
 * 改成掩码后一个动作恒等于一片叶子，仲裁时再按位逐个资源判赢家。
 *
 * 这一层是纯逻辑：不碰硬件、不碰 FreeRTOS、不碰 NVS，
 * 所以能在主机上做单元测试。
 */
#include "arb.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"

static const char *TAG = "arb";

/* ---------------------------------------------------------------- 状态 */

/** 一个资源的运行时状态（翻转计数、熔断、归属）。 */
typedef struct {
    bool has_value;    /**< 知道当前值了吗 */
    uint8_t last_value;/**< 上一次写入的值（用来算翻转） */
    int flips;         /**< 窗口内翻了几次 */
    int64_t flip_since;/**< 窗口起点 */
    bool frozen;       /**< 熔断中？ */
    int64_t frozen_at; /**< 熔断的时刻 */
    uint32_t owner_group;/**< 当前是哪个需求组在写 */
    int64_t last_write_at;
} arb_res_state_t;

static arb_res_state_t s_res[ARB_RES_COUNT];

/** 本轮收集到的意图。 */
static arb_intent_t s_intents[ARB_INTENT_MAX];
static int s_intent_count;

/** 这个资源是不是温室继电器（只有它们参与熔断）。 */
static bool res_is_zone(uint8_t res)
{
    return res < 6;
}

const char *arb_res_name(uint8_t res)
{
    switch (res) {
    case ARB_RES_ZONE1: return "温室1";
    case ARB_RES_ZONE2: return "温室2";
    case ARB_RES_ZONE3: return "温室3";
    case ARB_RES_ZONE4: return "温室4";
    case ARB_RES_ZONE5: return "温室5";
    case ARB_RES_ZONE6: return "温室6";
    case ARB_RES_POWER:  return "整机电源";
    case ARB_RES_TARGET: return "目标温度";
    case ARB_RES_MODE:   return "模式";
    default:             return "未知资源";
    }
}

/* ---------------------------------------------------------------- 意图表 */

void arb_reset(void)
{
    s_intent_count = 0;
}

int arb_push(const arb_intent_t *in)
{
    if (in == NULL || s_intent_count >= ARB_INTENT_MAX) {
        return -1;
    }
    s_intents[s_intent_count++] = *in;
    return 0;
}

int arb_count(void)
{
    return s_intent_count;
}

int arb_free_slots(void)
{
    return ARB_INTENT_MAX - s_intent_count;
}

const arb_intent_t *arb_intent_at(int i)
{
    if (i < 0 || i >= s_intent_count) {
        return NULL;
    }
    return &s_intents[i];
}

/**
 * @brief 两条意图谁赢。
 *
 * 三级比较：**优先级 → 需求组号 → 任务编号**。
 *
 * 优先级在最前：系统定时（云端那张老表）优先级 0，模型建的任务优先级 1，
 * 模型任务恒赢 —— 用户刚跟模型说的话比云端的老表更贴近当下。
 *
 * 组号大的赢 = 后说的赢（「我说关灯」比「我说开灯」晚，理应晚的说了算）。
 * 任务编号用来兜底（同组同优先级的两条规则，编号大的赢）。
 *
 * **不比较触发时刻** —— 那是「什么时候轮到它」，不是「谁说的」。
 */
static bool intent_beats(const arb_intent_t *a, const arb_intent_t *b)
{
    if (a->prio != b->prio) {
        return a->prio > b->prio;
    }
    if (a->group_id != b->group_id) {
        return a->group_id > b->group_id;
    }
    return a->task_id > b->task_id;
}

/* ---------------------------------------------------------------- 仲裁 */

int arb_resolve(int64_t now, const uint8_t *cur, arb_decision_t *out)
{
    int n = 0;

    for (int r = 0; r < ARB_RES_COUNT; r++) {
        out[r].apply = 0;
        out[r].skip = ARB_SKIP_NONE;
        out[r].res = (uint8_t)r;
        out[r].value = 0;
        out[r].task_id = 0;
        out[r].group_id = 0;

        arb_res_state_t *s = &s_res[r];

        /* 刚知道这个资源当前是多少（第一次用它） */
        if (!s->has_value) {
            s->has_value = 1;
            s->last_value = (cur != NULL) ? cur[r] : 0;
        }

        /* 熔断了？到冷却时间就放开（只有继电器会熔断） */
        if (s->frozen) {
            if (now - s->frozen_at >= ARB_FREEZE_SEC) {
                s->frozen = 0;
                s->flips = 0;
                s->flip_since = now;
            } else {
                out[r].skip = ARB_SKIP_FROZEN;
                continue;
            }
        }

        /* 找这个资源上的赢家 */
        const arb_intent_t *best = NULL;
        for (int i = 0; i < s_intent_count; i++) {
            if ((s_intents[i].res_mask & (1u << r)) == 0) {
                continue;
            }
            if (best == NULL || intent_beats(&s_intents[i], best)) {
                best = &s_intents[i];
            }
        }
        if (best == NULL) {
            continue; /* 这一轮没人要动这个资源 */
        }

        out[r].task_id = best->task_id;
        out[r].group_id = best->group_id;
        out[r].due_at = best->due_at;
        out[r].value = best->value;

        /* 幂等：值没变就别动（也不写 flash） */
        if (cur != NULL && cur[r] == best->value) {
            out[r].skip = ARB_SKIP_SAME;
            continue;
        }

        out[r].apply = 1;
        n++;
    }
    return n;
}

bool arb_task_won(uint32_t task_id, const arb_decision_t *dec)
{
    for (int i = 0; i < s_intent_count; i++) {
        if (s_intents[i].task_id != task_id) {
            continue;
        }
        if (s_intents[i].res_mask == 0) {
            return true; /* 提醒不占资源，永远算赢 */
        }
        if (dec == NULL) {
            continue;
        }
        for (int r = 0; r < ARB_RES_COUNT; r++) {
            if ((s_intents[i].res_mask & (1u << r)) == 0) {
                continue;
            }
            if (dec[r].task_id == task_id) {
                return true;
            }
        }
    }
    return false;
}

arb_result_t arb_task_result(uint32_t task_id, const arb_decision_t *dec,
                              uint8_t *out_res, uint32_t *out_winner)
{
    bool has_intent = false;
    bool won_res = false;
    bool lost_diff = false;
    bool all_frozen = true;
    uint8_t lost_res = 0;
    uint32_t winner = 0;

    for (int i = 0; i < s_intent_count; i++) {
        const arb_intent_t *in = &s_intents[i];
        if (in->task_id != task_id) {
            continue;
        }
        has_intent = true;
        if (in->res_mask == 0) {
            return ARB_RESULT_WON; /* 提醒不占资源，永远算赢 */
        }
        if (dec == NULL) {
            continue;
        }
        for (int r = 0; r < ARB_RES_COUNT; r++) {
            if ((in->res_mask & (1u << r)) == 0) {
                continue;
            }
            const arb_decision_t *d = &dec[r];
            if (d->task_id == task_id) {
                won_res = true;
                all_frozen = false;
                continue;
            }
            if (d->skip == ARB_SKIP_FROZEN) {
                continue; /* 熔断挡着，这个资源不算它输 */
            }
            all_frozen = false;
            if (d->task_id == 0) {
                continue; /* 这个资源没人要（不该发生） */
            }
            if (d->value != in->value) {
                /* 要的值不一样 = 真打架。记下第一个这样的资源，提示里要用。 */
                if (!lost_diff) {
                    lost_res = (uint8_t)r;
                    winner = d->task_id;
                }
                lost_diff = true;
            }
        }
    }

    if (won_res) {
        return ARB_RESULT_WON;
    }
    if (!has_intent) {
        return ARB_RESULT_BLOCKED; /* 这一轮它什么都没要 —— 别动它的状态 */
    }
    if (lost_diff) {
        if (out_res != NULL) {
            *out_res = lost_res;
        }
        if (out_winner != NULL) {
            *out_winner = winner;
        }
        return ARB_RESULT_LOST;
    }
    if (all_frozen) {
        return ARB_RESULT_BLOCKED;
    }
    return ARB_RESULT_SAME; /* 跟赢家要的是同一个值 */
}

/**
 * @brief 冲突输了之后，这条任务要不要删掉。
 *
 * 规矩只有一条：**一次性任务删，循环任务留。**
 *   - 一次性任务（到点只做一次的定时、只走一遍的流程）→ **删**。
 *     它没有「下一次」，被顶掉就永远执行不了，留着是僵尸。
 *   - 循环任务（周期定时、每天定时、条件任务、循环流程）→ **留**。
 *     这一轮让给后说的，下一轮照常参与。
 */
bool arb_drop_on_conflict(const task_t *t)
{
    if (t == NULL) {
        return false;
    }
    switch ((task_type_t)t->type) {
    case TASK_TYPE_TIMER:
        return t->period_sec <= 0;
    case TASK_TYPE_FLOW:
        return true;
    case TASK_TYPE_COND:
        return false;
    default:
        return false;
    }
}

/* ---------------------------------------------------------------- 熔断 */

/**
 * @brief 记一次真实写入（更新翻转计数与熔断状态）。
 *
 * **只有温室继电器参与熔断**：目标温度、模式、电源的翻转没有触点寿命问题，
 * 而条件任务每秒都参与仲裁，误熔断会让用户的设置莫名失效。
 *
 * @return true = 刚刚触发了熔断（调用方要通知用户）
 */
bool arb_record_write(uint8_t res, uint8_t value, int64_t now)
{
    if (res >= ARB_RES_COUNT || !res_is_zone(res)) {
        return false;
    }
    arb_res_state_t *s = &s_res[res];

    if (!s->has_value) {
        s->has_value = 1;
        s->last_value = value;
        return false;
    }
    if (value == s->last_value) {
        return false; /* 没变，不算翻转 */
    }

    if (now - s->flip_since > ARB_FLIP_WINDOW_SEC) {
        s->flip_since = now;
        s->flips = 0;
    }
    s->flips++;
    s->last_value = value;
    s->owner_group = 0; /* 归属由调用方在 arb_note_owner 里补 */
    s->last_write_at = now;

    if (s->flips >= ARB_FLIP_MAX && !s->frozen) {
        s->frozen = 1;
        s->frozen_at = now;
        ESP_LOGW(TAG, "%s 在 %d 秒内翻了 %d 次，熔断 %d 秒",
                 arb_res_name(res), ARB_FLIP_WINDOW_SEC, s->flips, ARB_FREEZE_SEC);
        return true;
    }
    return false;
}

void arb_note_owner(uint8_t res, uint32_t group_id, int64_t now)
{
    if (res >= ARB_RES_COUNT) {
        return;
    }
    s_res[res].owner_group = group_id;
    s_res[res].last_write_at = now;
}

bool arb_frozen(uint8_t res)
{
    if (res >= ARB_RES_COUNT) {
        return false;
    }
    return s_res[res].frozen;
}

void arb_unfreeze_all(void)
{
    for (int r = 0; r < ARB_RES_COUNT; r++) {
        s_res[r].frozen = 0;
        s_res[r].flips = 0;
        s_res[r].flip_since = 0;
    }
}

/* ---------------------------------------------------------------- 冲突判定 */

/** 这个动作会动到哪些资源（掩码）。 */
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
        return 0; /* 提醒不占资源 */
    }
}

/** 一条任务会动到哪些资源（流程任务看每一步）。 */
bool arb_task_touches(const task_t *t, uint8_t res)
{
    if (t == NULL || res >= ARB_RES_COUNT) {
        return false;
    }
    uint16_t bit = (uint16_t)(1u << res);

    if (t->type == TASK_TYPE_FLOW) {
        for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
            if (action_mask(&t->steps[i].act) & bit) {
                return true;
            }
        }
        return false;
    }
    return (action_mask(&t->action) & bit) != 0;
}

/**
 * @brief 这条任务会不会把某个资源改成跟 value 不一样的值。
 *
 * 给「用户手动操作」用：手动把某路设成强制关之后，要找出哪些任务会把它
 * 改回去 —— 那些任务得暂停。
 */
bool arb_task_opposes(const task_t *t, uint8_t res, uint8_t value)
{
    if (t == NULL || res >= ARB_RES_COUNT) {
        return false;
    }
    uint16_t bit = (uint16_t)(1u << res);

    if (t->type == TASK_TYPE_FLOW) {
        for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
            const task_action_t *a = &t->steps[i].act;
            if ((action_mask(a) & bit) == 0) {
                continue;
            }
            if (a->act == TASK_ACT_ZONE) {
                /* 三态：0 交回自动 / 1 强制开 / 2 强制关。
                   手动设的值跟任务要的不一样就算对立 —— 包括「交回自动」，
                   因为手动接管本来就是要把温控踢开。 */
                if ((uint8_t)a->value != value) {
                    return true;
                }
            } else if ((uint8_t)a->value != value) {
                return true;
            }
        }
        return false;
    }

    const task_action_t *a = &t->action;
    if ((action_mask(a) & bit) == 0) {
        return false;
    }
    return (uint8_t)a->value != value;
}

/**
 * @brief 这条任务在某个资源上想要的��。
 *
 * 流程任务看每一步：取**第一个**动这个资源的步骤的值。
 * 找不到说明这条任务不碰这个资源，返回 0（调用方会先用 arb_task_touches 判）。
 */
static uint8_t task_wanted_value(const task_t *t, uint8_t res)
{
    if (t == NULL || res >= ARB_RES_COUNT) {
        return 0;
    }
    uint16_t bit = (uint16_t)(1u << res);

    if (t->type == TASK_TYPE_FLOW) {
        for (int i = 0; i < t->step_count && i < TASK_STEP_MAX; i++) {
            if (action_mask(&t->steps[i].act) & bit) {
                return (uint8_t)t->steps[i].act.value;
            }
        }
        return 0;
    }
    if ((action_mask(&t->action) & bit) == 0) {
        return 0;
    }
    return (uint8_t)t->action.value;
}

/**
 * @brief 两条任务会不会抢同一个输出。
 *
 * 「抢」= 动同一个资源，不管要的值一不一样。
 */
bool arb_tasks_conflict(const task_t *a, const task_t *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    for (int r = 0; r < ARB_RES_COUNT; r++) {
        if (arb_task_touches(a, (uint8_t)r) && arb_task_touches(b, (uint8_t)r)) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 两条任务会不会「互相打架」—— 动同一硬件、要相反的值。
 *
 * 同一条需求底下的几条规则不算（恒温器的两个分支，本来就靠阈值分开）。
 */
bool arb_tasks_oppose(const task_t *a, const task_t *b)
{
    return arb_tasks_oppose_res(a, b, NULL);
}

bool arb_tasks_oppose_res(const task_t *a, const task_t *b, uint8_t *out_res)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    for (int r = 0; r < ARB_RES_COUNT; r++) {
        if (!arb_task_touches(a, (uint8_t)r) || !arb_task_touches(b, (uint8_t)r)) {
            continue;
        }
        /* 两边要的值不一样才算打架 */
        uint8_t va = task_wanted_value(a, (uint8_t)r);
        uint8_t vb = task_wanted_value(b, (uint8_t)r);
        if (va != vb) {
            if (out_res != NULL) {
                *out_res = (uint8_t)r;
            }
            return true;
        }
    }
    return false;
}

/**
 * @brief 找出会跟新任务抢同一个输出的既有任务。
 */
uint32_t arb_find_conflict(const task_t *new_task, const task_t *table, int count,
                           char *out, size_t out_len, int *out_res)
{
    if (new_task == NULL || table == NULL) {
        return 0;
    }
    for (int i = 0; i < count; i++) {
        if (table[i].group_id == new_task->group_id) {
            continue; /* 同一条需求的规则不算冲突 */
        }
        if (table[i].state == TASK_ST_PAUSED) {
            continue; /* 用户已经让它让位了 */
        }
        uint8_t res = 0;
        if (!arb_tasks_oppose_res(new_task, &table[i], &res)) {
            continue;
        }
        if (out_res != NULL) {
            *out_res = res;
        }
        if (out != NULL && out_len > 0) {
            snprintf(out, out_len, "%s", table[i].title);
        }
        return table[i].id;
    }
    return 0;
}

/**
 * @brief 找出跟新任务冲突、而且是**更早说的**那几条（= 会被新任务顶掉的）。
 *
 * 「更早说的」= 需求组号更小（组号单调递增，后说的组号大）。
 */
int arb_find_older_conflicts(const task_t *new_task, const task_t *table, int count,
                             uint32_t *out_ids, int max_ids)
{
    if (new_task == NULL || table == NULL || out_ids == NULL) {
        return 0;
    }
    int found = 0;
    for (int i = 0; i < count && found < max_ids; i++) {
        if (table[i].group_id == new_task->group_id) {
            continue;
        }
        if (table[i].group_id >= new_task->group_id) {
            continue; /* 不是更早说的 */
        }
        if (table[i].state == TASK_ST_PAUSED) {
            continue;
        }
        if (!arb_tasks_oppose_res(new_task, &table[i], NULL)) {
            continue;
        }
        out_ids[found++] = table[i].id;
    }
    return found;
}
