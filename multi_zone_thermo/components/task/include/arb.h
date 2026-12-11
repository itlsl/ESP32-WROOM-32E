/**
 * @file arb.h
 * @brief 资源仲裁（arb.c）：多个任务抢同一个输出时的裁决规则。
 *
 * 能被任务改写的输出有九个：六路温室加热继电器、整机电源、目标温度、模式。
 * 任务却有十几条。两条任务同时要动同一路继电器时，如果不定规则，
 * 结果就取决于任务在表里的位置 —— 用户看到的是「有时候开有时候关」，没法预期。
 *
 * 这一层是纯逻辑：不碰硬件、不碰 FreeRTOS、不碰 NVS，
 * 所以能在主机上做单元测试。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "taskmgr.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 能被任务改写的输出资源。
 *
 * 「提醒」不算资源 —— 它不碰硬件，没有冲突可言。
 *
 * 不进仲裁的：目标温度上限、启用掩码、模式回差。
 *   - 上限与掩码是**接线事实与安全边界**，改了会让加热器误动作，压根不给模型；
 *   - 回差是参数不是输出状态，同一模式只有一个值。
 */
typedef enum {
    ARB_RES_ZONE1 = 0, /**< 温室 1 的加热继电器 */
    ARB_RES_ZONE2,
    ARB_RES_ZONE3,
    ARB_RES_ZONE4,
    ARB_RES_ZONE5,
    ARB_RES_ZONE6,
    ARB_RES_POWER,  /**< 整机总开关 */
    ARB_RES_TARGET, /**< 整机目标温度 */
    ARB_RES_MODE,   /**< 模式 */
    ARB_RES_COUNT
} arb_res_id_t;

/** 「不占资源」的标记（提醒类动作）。 */
#define ARB_RES_NONE 0xFF

/**
 * @brief 资源掩码的位定义。
 *
 * 叶子带掩码而不是单个资源：一个动作恒等于一片叶子，
 * 「全部温室」就是掩码 bit0~5 全置上，不用拆成六片。
 */
#define ARB_MASK_ZONE_ALL  0x003FU  /* bit0~5 = 温室 1~6 */
#define ARB_MASK_POWER     0x0040U  /* bit6 */
#define ARB_MASK_TARGET    0x0080U  /* bit7 */
#define ARB_MASK_MODE      0x0100U  /* bit8 */

/**
 * @brief 意图表最多能收几条。
 *
 * **必须按任务数算，不能写死** —— 写死会出现「意图表满了，后面的任务
 * 永远排不上队」：收集是固定顺序扫的，每轮都是前面那批先占满格子，
 * 「下一秒再试」是假的。掩码方案下一个动作只占一条，按任务数算就**永远不会满**。
 */
#define ARB_INTENT_MAX (CONFIG_MZT_TASK_MAX + 2)

/**
 * @brief 翻转熔断：多少秒内翻了几次就冻结。
 *
 * 继电器触点有寿命，来回打摆既烧触点又没意义
 * （多半是两条任务在互相顶）。冻结后不再接受写入，冷却完自动放开。
 *
 * **只对六路继电器生效**：目标温度、模式、电源的翻转没有触点寿命问题，
 * 而条件任务每秒参与，误熔断会让用户的设置莫名失效。
 */
#ifndef CONFIG_MZT_ARB_FLIP_WINDOW_SEC
#define CONFIG_MZT_ARB_FLIP_WINDOW_SEC 60
#endif
#define ARB_FLIP_WINDOW_SEC CONFIG_MZT_ARB_FLIP_WINDOW_SEC

#ifndef CONFIG_MZT_ARB_FLIP_MAX
#define CONFIG_MZT_ARB_FLIP_MAX 6
#endif
#define ARB_FLIP_MAX CONFIG_MZT_ARB_FLIP_MAX

/** 熔断后多久自动解除（秒）。 */
#ifndef CONFIG_MZT_ARB_FREEZE_SEC
#define CONFIG_MZT_ARB_FREEZE_SEC 300
#endif
#define ARB_FREEZE_SEC CONFIG_MZT_ARB_FREEZE_SEC

/**
 * @brief 意图的优先级。
 *
 * 数值大的赢。分两档：
 *   - `ARB_PRIO_SYSTEM` = 0：现有的 `scheduler` 定时表（云端那张老的）
 *   - `ARB_PRIO_MODEL`  = 1：模型建的���务
 *
 * 模型任务恒压过系统定时：用户刚跟模型说的话，比云端那张老表更贴近当下。
 */
#define ARB_PRIO_SYSTEM 0
#define ARB_PRIO_MODEL  1

/** 一次「我要改某些资源」的意图。 */
typedef struct {
    uint32_t task_id;  /**< 谁提的 */
    uint32_t group_id; /**< 哪个需求提的（组号大的 = 后说的 = 它赢） */
    int64_t due_at;    /**< 触发时刻（只用于日志核对，**不参与**胜负判定） */
    uint16_t res_mask; /**< 资源掩码；0 = 不占资源（提醒类） */
    uint8_t value;     /**< 目标值 */
    uint8_t prio;      /**< ARB_PRIO_* */
} arb_intent_t;

/** 仲裁的结果：一个资源最后由谁写。 */
typedef struct {
    uint8_t apply;    /**< 1 = 真的要动 */
    uint8_t res;      /**< arb_res_id_t */
    uint8_t value;    /**< 目标值 */
    uint8_t skip;     /**< arb_skip_t：没动的原因 */
    uint32_t task_id;
    uint32_t group_id;
    int64_t due_at;
} arb_decision_t;

/** 没动的原因。 */
typedef enum {
    ARB_SKIP_NONE = 0, /**< 没跳过 */
    ARB_SKIP_SAME,     /**< 值跟现在一样，不用动 */
    ARB_SKIP_FROZEN    /**< 熔断冻结中 */
} arb_skip_t;

/**
 * @brief 一条任务这一轮的结果。
 *
 * 「输」有两种，性质完全不同：
 *   - LOST   真打架：两条任务要的值不一样（一开一关）→ 输的那条要退场。
 *   - SAME   不打架：两条任务要的值一样（都开）→ 说的其实是一件事。
 */
typedef enum {
    ARB_RESULT_WON = 0, /**< 抢到了 */
    ARB_RESULT_SAME,    /**< 跟赢家要同一个值 —— 算它做成了 */
    ARB_RESULT_LOST,    /**< 真打架输了 */
    ARB_RESULT_BLOCKED  /**< 资源被熔断冻结，谁都没动 —— 下一轮再来 */
} arb_result_t;

/** 资源的名字（给用户看的）。 */
const char *arb_res_name(uint8_t res);

/** 清空意图表（每轮收集开始前调）。 */
void arb_reset(void);

/**
 * @brief 收一条意图。
 * @return 0 = 收下了；-1 = 意图表满了
 */
int arb_push(const arb_intent_t *in);

/** 这一轮收了几条意图。 */
int arb_count(void);

/** 意图表还剩几个空位。 */
int arb_free_slots(void);

/** 取第 i 条意图（i 从 0 起）。 */
const arb_intent_t *arb_intent_at(int i);

/**
 * @brief 仲裁：每个资源挑出一个赢家。
 *
 * @param now 现在（epoch 秒）
 * @param cur 各资源当前的值（调用方用 zone_ctrl 的 getter 填）
 * @param out 决策表（ARB_RES_COUNT 项）
 * @return 有几个资源真的要动
 */
int arb_resolve(int64_t now, const uint8_t *cur, arb_decision_t *out);

/**
 * @brief 这条任务这一轮抢到了没有？
 */
bool arb_task_won(uint32_t task_id, const arb_decision_t *dec);

/**
 * @brief 这条任务这一轮的结果。
 */
arb_result_t arb_task_result(uint32_t task_id, const arb_decision_t *dec,
                              uint8_t *out_res, uint32_t *out_winner);

/**
 * @brief 冲突输了之后，这条任务要不要删掉。
 *
 * 规矩只有一条：**一次性任务删，循环任务留。**
 */
bool arb_drop_on_conflict(const task_t *t);

/**
 * @brief 记一次真实写入（更新翻转计数与熔断状态）。
 *
 * @return true = 刚刚触发了熔断（调用方要通知用户）
 */
bool arb_record_write(uint8_t res, uint8_t value, int64_t now);

/** 记下「这次是哪个需求组写的」。 */
void arb_note_owner(uint8_t res, uint32_t group_id, int64_t now);

/** 某个资源是不是被熔断了。 */
bool arb_frozen(uint8_t res);

/** 把所有资源解冻（改任务、删任务时调 —— 打架的根源可能已经没了）。 */
void arb_unfreeze_all(void);

/** 一个任务会动到哪些资源（流程任务看每一步）。 */
bool arb_task_touches(const task_t *t, uint8_t res);

/**
 * @brief 这条任务会不会把某个资源改成跟 value 不一样的值。
 *
 * 给「用户手动操作」用：手动把某路设成强制关之后，要找出哪些任务会把它
 * 改回去 —— 那些任务得暂停。
 */
bool arb_task_opposes(const task_t *t, uint8_t res, uint8_t value);

/** 两条任务会不会抢同一个输出。 */
bool arb_tasks_conflict(const task_t *a, const task_t *b);

/**
 * @brief 两条任务会不会「互相打架」—— 动同一硬件、要相反的值。
 *
 * 同一条需求底下的几条规则不算（恒温器的两个分支，本来就靠阈值分开）。
 */
bool arb_tasks_oppose(const task_t *a, const task_t *b);

/**
 * @brief 跟 arb_tasks_oppose() 一样，但顺手告诉你在**哪个资源**上打架。
 */
bool arb_tasks_oppose_res(const task_t *a, const task_t *b, uint8_t *out_res);

/**
 * @brief 找出会跟新任务抢同一个输出的既有任务。
 */
uint32_t arb_find_conflict(const task_t *new_task, const task_t *table, int count,
                           char *out, size_t out_len, int *out_res);

/**
 * @brief 找出跟新任务冲突、而且是**更早说的**那几条（= 会被新任务顶掉的）。
 */
int arb_find_older_conflicts(const task_t *new_task, const task_t *table, int count,
                             uint32_t *out_ids, int max_ids);

#ifdef __cplusplus
}
#endif
