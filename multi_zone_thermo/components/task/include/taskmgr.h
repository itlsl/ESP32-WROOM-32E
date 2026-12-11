/**
 * @file taskmgr.h
 * @brief 任务：定时 / 条件 / 流程三类（多温区温控版）。
 *
 * 任务和「工具调用」的分界：**任务承诺的是「以后」，工具调用是「现在」。**
 * 「把 3 号加热管关掉」不是任务（当场做完），「温度超过 30 度就把 3 号关掉」才是。
 *
 * 三类任务：
 *   - 定时：到点做一次，或者每隔一段时间做一次；
 *   - 条件：某个读数持续满足一段时间才做（温度超过 30℃ 就强制关 3 号）；
 *   - 流程：一串动作按顺序做（关 3 号 → 等 5 分钟 → 开）。
 *
 * **所有写硬件的动作都走 `zone_ctrl`**，绝不直连 `relay` ——
 * `zone_ctrl` 是温控的唯一真源，直写继电器会被它下一秒覆盖掉。
 *
 * 名字用 taskmgr 而不是 task：头文件叫 task.h 会和 FreeRTOS 的
 * freertos/task.h 撞车。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ESP-IDF 会自动注入 sdkconfig.h；主机单元测试里没有这个头文件，
   用 __has_include 挡一下，缺省值与固件默认值一致。 */
#if defined(__has_include) && __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif

#ifndef CONFIG_MZT_TASK_MAX
#define CONFIG_MZT_TASK_MAX 12
#endif

/**
 * @brief 底层规则条数上限。
 *
 * 一条用户需求可能由好几条规则组成（「低于 20 度开、高于则关」是两条），
 * 规则条数上限 = 组数上限 × 每组规则数上限。
 */
#define TASK_MAX CONFIG_MZT_TASK_MAX

/**
 * @brief 需求组数量上限 —— 任务栏里最多装几条「需求」。
 *
 * 底层的一条需求可能由好几条规则组成，但它们在任务栏里占**一个**位置。
 */
#ifndef CONFIG_MZT_TASK_GROUP_MAX
#define CONFIG_MZT_TASK_GROUP_MAX 4
#endif

#define TASK_GROUP_MAX CONFIG_MZT_TASK_GROUP_MAX

/**
 * @brief 一个需求组里最多几条规则。
 */
#ifndef CONFIG_MZT_TASK_RULES_PER_GROUP_MAX
#define CONFIG_MZT_TASK_RULES_PER_GROUP_MAX 3
#endif

#define TASK_RULES_PER_GROUP_MAX CONFIG_MZT_TASK_RULES_PER_GROUP_MAX

/**
 * @brief 「全部温室」的通道编号。
 *
 * 用户说「把加热管都关了」没说是哪一路时，默认就是六路都动。
 */
#define ZONE_CH_ALL 0

/** 标题上限（UTF-8 字节）。中文一个字 3 字节，48 字节够放 16 个汉字。 */
#define TASK_TITLE_MAX 48

/** 「原始那句话」上限：用户当时怎么说、模型怎么理解，记下来备查。 */
#define TASK_SOURCE_MAX 64

/** 流程任务最多几步。 */
#define TASK_STEP_MAX 6

/** 流程里一步的等待上限（秒）。超过一小时的等待不合理 —— 流程会一直占着位置。 */
#define TASK_STEP_WAIT_MAX 3600

/** 设备所在时区（秒）。本项目面向国内用户，固定 UTC+8。 */
#define TASK_TZ_OFFSET_SEC (8 * 3600)

/* ------------------------------------------------------------------ */
/* 条件                                                                */
/* ------------------------------------------------------------------ */

/**
 * @brief 条件的数据源。
 *
 * 6 路 NTC（温室 1~6）+ 环境温度 + 环境湿度。
 *
 * 「环境湿度」作为条件源看着奇怪，但空调除湿、喷雾这类需求都用得上；
 * 而且它跟温度是**不同的传感器**（SHT4x vs NTC），分开列清楚，
 * 模型才不会把「温室3 的温度」和「环境湿度」混为一谈。
 */
typedef enum {
    COND_SRC_NONE = 0,   /**< 无条件 */
    COND_SRC_ZONE1 = 1,  /**< 温室 1 的 NTC */
    COND_SRC_ZONE2 = 2,
    COND_SRC_ZONE3 = 3,
    COND_SRC_ZONE4 = 4,
    COND_SRC_ZONE5 = 5,
    COND_SRC_ZONE6 = 6,
    COND_SRC_ENV_TEMP = 7, /**< SHT4x 的环境温度 */
    COND_SRC_ENV_HUMI = 8, /**< SHT4x 的环境湿度 */
    COND_SRC_COUNT
} cond_src_t;

/**
 * @brief 一个条件。
 *
 * `src == COND_SRC_NONE` 表示「无条件」。
 */
typedef struct {
    uint8_t src;       /**< cond_src_t */
    uint8_t above;     /**< 1 = 高于阈值才成立，0 = 低于才成立 */
    float thr;         /**< 阈值：温度是℃，湿度是 %RH */
    int32_t hold_sec;  /**< 要连续满足多少秒才算数 */
} task_cond_t;

/** 条件阈值的合法区间（按源区分）。 */
#define COND_TEMP_MIN_C   (-10.0f)
#define COND_TEMP_MAX_C   (100.0f)
#define COND_HUMI_MIN_PCT (0.0f)
#define COND_HUMI_MAX_PCT (100.0f)

/** 条件要持续多久的上限（秒）：一天。 */
#define COND_HOLD_MAX_SEC 86400

/* ------------------------------------------------------------------ */
/* 动作                                                                */
/* ------------------------------------------------------------------ */

/** 任务要执行的动作。 */
typedef enum {
    TASK_ACT_ZONE = 0,  /**< 接管某一路温室的加热继电器 */
    TASK_ACT_POWER,     /**< 整机总开关 */
    TASK_ACT_TARGET,    /**< 改整机目标温度 */
    TASK_ACT_MODE,      /**< 切模式 */
    TASK_ACT_REMIND,    /**< 只发一条提醒，不碰硬件 */
    TASK_ACT_COUNT
} task_act_t;

/**
 * @brief 动作参数（按 act 解释）。
 *
 * `value` 的含义随 act 变：
 *   - ZONE  ：0 交回自动 / 1 强制开 / 2 强制关
 *   - POWER ：0 关 / 1 开
 *   - TARGET：目标温度（整数℃）
 *   - MODE  ：模式码（0/2/3/4/5）
 */
typedef struct {
    uint8_t act;  /**< task_act_t */
    int32_t zone; /**< TASK_ACT_ZONE：1~6；ZONE_CH_ALL(0) = 全部六路 */
    int32_t value;
} task_action_t;

/** 流程任务的一步。 */
typedef struct {
    task_action_t act;
    int32_t wait_sec;   /**< 执行这一步之前先等多少秒 */
    task_cond_t cond;   /**< src == COND_SRC_NONE = 无条件 */
} task_step_t;

/* ------------------------------------------------------------------ */
/* 任务                                                                */
/* ------------------------------------------------------------------ */

/** 任务类型。 */
typedef enum {
    TASK_TYPE_TIMER = 0, /**< 定时：到点做 */
    TASK_TYPE_COND,      /**< 条件：读数满足才做 */
    TASK_TYPE_FLOW,      /**< 流程：一串动作按顺序做 */
    TASK_TYPE_COUNT
} task_type_t;

/** 任务状态。 */
typedef enum {
    TASK_ST_PENDING = 0, /**< 待执行 */
    TASK_ST_RUNNING,     /**< 运行中（流程任务正在走步骤） */
    TASK_ST_DONE,        /**< 已完成（一次性任务做完了） */
    TASK_ST_FAILED,      /**< 失败 */
    TASK_ST_PAUSED,      /**< 已暂停 */
    TASK_ST_COUNT
} task_state_t;

/** 一条任务。 */
typedef struct {
    uint32_t id;
    uint32_t group_id;     /**< 需求组：同一句话拆出的多条任务归为一组显示 */
    /**
     * @brief 需求在任务栏里的位置（**越大越靠前**）。同组所有规则共用一个值。
     *
     * 队列不落盘，重启后靠这个位置号重建顺序 —— 没有它，
     * 「删了旧的、塞个新的」这条路上重启后位置就变了。
     */
    uint32_t pos;
    uint8_t type;          /**< task_type_t */
    uint8_t state;         /**< task_state_t */
    uint8_t step_count;    /**< 流程任务的总步数 */
    uint8_t cur_step;      /**< 流程任务当前走到第几步 */
    uint8_t cond_fired;    /**< 条件已触发过（边沿触发：条件持续满足不重复执行） */
    uint8_t daily_hour;    /**< 每天几点开始（流程任务用；0~23，0xFF = 不用） */
    uint8_t daily_min;     /**< 每天几分开始（流程任务用；0~59，0xFF = 不用） */
    /**
     * @brief 「只此一次」的任务推迟了几天（0 = 下一个该时刻，1 = 明天，2 = 后天）。
     *
     * 「今晚9点」和「明晚9点」时刻一样、日子不同 —— 只靠 daily_hour/min
     * 分不出来，会导致任务当天晚上就执行了（源项目实测踩过）。
     */
    uint8_t day_offset;

    task_action_t action;  /**< 定时/条件任务要做的动作 */
    task_cond_t cond;      /**< 条件任务的条件 */
    int32_t period_sec;    /**< 周期任务的间隔；0 = 只做一次 */
    int32_t max_runs;      /**< 执行次数上限；0 = 不限 */
    int32_t min_gap_sec;   /**< 两次执行最小间隔；0 = 不限 */

    int64_t due_at;        /**< 下次到期时刻（epoch 秒） */
    int64_t created_at;
    int64_t last_run_at;
    int64_t cond_since;    /**< 条件从什么时候开始满足（0 = 没在满足） */
    uint32_t run_count;

    char title[TASK_TITLE_MAX];
    char source[TASK_SOURCE_MAX];
    task_step_t steps[TASK_STEP_MAX];
} task_t;

/**
 * @brief 建任务的请求：agent 把模型的参数解析成这个结构，再交给 task_check() 判定。
 *
 * 解析（模型说了什么 → 哪个字段）与判定（数值合不合法）是两回事：
 * 解析在 agent 层，判定在这里。
 */
typedef struct {
    uint8_t type;           /**< task_type_t */
    uint32_t group_id;      /**< 需求组：0 = 不分组（自己一个组） */
    char title[TASK_TITLE_MAX];
    char source[TASK_SOURCE_MAX];

    int32_t delay_minutes;  /**< 首次延迟（分钟）；0 = 不用 */
    int32_t repeat_minutes; /**< 重复间隔（分钟）；0 = 只做一次 */
    int32_t daily_hour;     /**< 每天几点（0~23）；-1 = 不用 */
    int32_t daily_min;      /**< 每天几分（0~59）；-1 = 不用 */
    /** 1 = 只做这一次（只在配了 daily 时有意义）：「今晚10点关一次」vs「每天10点关」 */
    uint8_t once;
    /** 0~365；只在 once 时有意义 */
    int32_t day_offset;

    task_cond_t cond;       /**< 条件任务的条件 */
    task_action_t act;      /**< 定时/条件任务的动作 */
    uint8_t step_count;     /**< 流程任务的步数 */
    task_step_t steps[TASK_STEP_MAX];

    /**
     * @brief >0 = 沿用原来的到期时刻（改任务时用；新建任务时恒为 0）。
     *
     * 「30分钟后关」这种延迟型定时任务，到期时刻没法反推成分钟数
     * （建完之后时间已经过去一半了）。所以改任务时如果用户没提时间，
     * 就把这个字段设成旧任务的到期时刻 —— 原样保留。
     */
    int64_t keep_due_at;
} task_req_t;

/**
 * @brief 「改一条任务」的输入：**只写要改的字段，没写的沿用原来的**。
 *
 * 每个字段后面的 `has_` 标志就是「模型给没给」—— 0/1 是合法取值，
 * 不能拿值本身当「给没给」的判断。
 */
typedef struct {
    uint8_t has_kind;    /**< 改任务类型 */
    uint8_t type;        /**< task_type_t */
    uint8_t has_title;   /**< 改任务名 */
    char title[TASK_TITLE_MAX];
    uint8_t has_source;  /**< 改「用户当初的原话」 */
    char source[TASK_SOURCE_MAX];
    uint8_t has_delay;   /**< 改「多久以后做」（分钟） */
    int32_t delay_minutes;
    uint8_t has_repeat;  /**< 改「每隔多久做一次」（分钟） */
    int32_t repeat_minutes;
    uint8_t has_daily;   /**< 改「每天几点做」 */
    int32_t daily_hour;
    int32_t daily_min;
    uint8_t has_once;    /**< 改「只做一次」 */
    uint8_t once;
    uint8_t has_days;    /**< 改「推迟几天」（1 = 明天，2 = 后天） */
    int32_t day_offset;
    uint8_t has_cond;    /**< 改条件（整组替换） */
    task_cond_t cond;
    uint8_t has_act;     /**< 改动作 */
    task_action_t act;
    uint8_t has_steps;   /**< 改流程的步骤（整组替换） */
    uint8_t step_count;
    task_step_t steps[TASK_STEP_MAX];
} task_modify_t;

/** 任务执行完的通知（往会话里冒一条，让用户和模型都知道任务生效了）。 */
typedef void (*task_notify_cb_t)(const char *text, void *ctx);

/**
 * @brief 墙钟时间源：返回当前 epoch 秒。
 *
 * task 自己不认得网络，也不认得 SNTP —— 上层把时间源注入进来。
 * 返回负数表示「还不知道现在几点」（还没联网校过时），这时定时与流程任务
 * 建不了 —— 算不出到期时刻就别硬建。
 */
typedef int64_t (*task_now_cb_t)(void);

/** 初始化：读 NVS 恢复任务表，起调度任务。 */
esp_err_t task_init(void);

/**
 * @brief 恢复出厂：清空任务表（含 NVS）。
 *
 * 任务键是动态的 `t<id>`，没法在 factory_reset 的静态擦除表里逐条列出来，
 * 所以由这里整片擦。
 */
esp_err_t task_factory_reset(void);

/**
 * @brief 判定一份建任务请求合不合法。
 *
 * 判不过就拒，不猜、不钳 —— 「模型想说 3 号，结果建成 1 号」这种偏差
 * 比直接拒绝更糟。
 *
 * @param req         请求（**会被就地修正**）
 * @param reason      拒绝原因（放不下就不写）
 * @param reason_len  reason 缓冲长度
 */
esp_err_t task_check(task_req_t *req, char *reason, size_t reason_len);

/**
 * @brief 新建一条任务。内部会再判一次，判不过就失败。
 *
 * ⚠️ **会就地改写 `req->group_id`**：请求里没给组号（0）时，
 * 这里会分配一个新的写进去。
 *
 * 复制请求结构体之后再调 `task_add()` 时，**记得把 `group_id` 清回 0** ——
 * 否则第二条会落进第一条的组，任务栏上显示成一条需求，
 * 冲突检测也跟着失灵（源项目实测踩过）。
 */
esp_err_t task_add(task_req_t *req, uint32_t *out_id);

/** 删除一条任务。 */
esp_err_t task_delete(uint32_t id);

/**
 * @brief 申请一个新的需求组号。
 *
 * **一个用户需求 = 一个组。** 组号单调递增，不复用。
 */
uint32_t task_group_alloc(void);

/** 删除一个需求组里的全部任务。 */
esp_err_t task_delete_group(uint32_t group_id);

/**
 * @brief 改一个需求：**只改模型给了的字段，其余沿用原来的**，位置不变。
 *
 * 做法是「按新内容重建一条需求，把旧的那条替换掉」——
 * 新需求**继承旧需求的位置号**，位置就稳住了。
 */
esp_err_t task_modify_group(uint32_t group_id, const task_modify_t *mod,
                             char *reason, size_t reason_len);

/**
 * @brief 一个叶子任务 —— 一条任务展开到最小时的执行单元。
 *
 * **叶子 = (哪些硬件, 要什么值, 什么时候生效, 什么条件)**
 *
 * 与源项目的一个关键差别：**叶子带资源掩码而不是单个资源**。
 * 源项目是「3 个资源 × 6 步 = 12 片」，这里是「9 个资源 × 6 步」，
 * 拆成单资源就要 36 片 × 32 字节 = 1.1KB，放在 6KB 的 httpd 栈上太险。
 * 改成掩码后**一个动作恒等于 1 片**，流程 6 步 = 6 片。
 */
typedef struct {
    uint16_t res_mask;   /**< 资源掩码：bit0~5 = 温室1~6；bit6 = 电源；bit7 = 目标温度；bit8 = 模式 */
    uint8_t value;       /**< 掩码内所有资源取同一个值 */
    /** 1 = 定时叶子（`t0`~`t1` 是确切时段）；0 = 条件叶子（条件成立期间）。 */
    uint8_t timed;
    uint8_t cond_src;    /**< 条件源（COND_SRC_NONE = 无条件） */
    uint8_t cond_above;  /**< 1 = 高于阈值才生效，0 = 低于才生效 */
    uint8_t step_index;  /**< 流程任务的第几步（0 起）；非流程任务 = 0 */
    int64_t t0;          /**< 定时叶子的生效起点（epoch 秒） */
    int64_t t1;          /**< 定时叶子的生效终点（epoch 秒） */
    float cond_thr;      /**< 条件阈值 */
} task_leaf_t;

/**
 * @brief 一条任务展开出来的叶子数量上限。
 *
 * 掩码方案下：流程 6 步 = 6 片，其余 1 片。
 */
#define TASK_LEAF_MAX 8

/**
 * @brief 把一条任务展开成叶子。
 *
 * 叶子是**算出来的**，不是存的 —— 不用改存储结构，展开一次只花几微秒。
 */
int task_leaves(const task_t *t, task_leaf_t *out, int max);

/** 暂停 / 恢复一个需求组里的全部任务。 */
esp_err_t task_set_group_paused(uint32_t group_id, bool paused);

/**
 * @brief 用户手动改了某个资源：把会把它改回去的**需求整条**暂停。
 *
 * 暂停的单位是**需求**（任务栏里的一张卡片），不是单条规则。
 */
esp_err_t task_pause_opposed(uint8_t res, uint8_t value,
                             int *out_paused, char *out_text, size_t out_len);

/**
 * @brief 只读判断：现在把某个资源设成 value，会不会被条件任务立刻改回去。
 *
 * 只看**条件任务**：它在条件成立期间每一轮都参与仲裁。
 */
bool task_override_owner(uint8_t res, uint8_t value, float temp, bool temp_ok,
                         char *out_title, size_t out_len);

/** 清空整个任务栏。 */
void task_clear_all(int *out_groups, int *out_rules);

/**
 * @brief 把一条任务描述成一句人话。
 */
void task_describe_one(const task_t *t, char *out, size_t len);

/** 只描述任务「要做什么」。 */
void task_describe_action(const task_t *t, char *out, size_t len);

/** 只描述任务「什么时候做」。 */
void task_describe_when(const task_t *t, char *out, size_t len);

/** 整个任务栏说成人话（给**用户**看的那份清单）。 */
int task_describe_user(char *out, size_t len);

/** 一条需求说成人话（给用户看）。 */
void task_describe_user_one(int index, char *out, size_t len);

/**
 * @brief 这条任务是不是「做完即走」的一次性任务。
 *
 * 判据看的是任务的**行为**：
 *   - 定时且没有重复间隔 → 一次性；
 *   - 定时且有重复间隔或每天几点 → 循环；
 *   - 流程 → 一次性；
 *   - 条件 → 循环。
 */
bool task_is_once(const task_t *t);

/**
 * @brief 一个需求组的快照 —— 网页渲染一张卡片要的东西。
 */
typedef struct {
    uint32_t group_id;                    /**< 组号 */
    uint32_t task_ids[TASK_RULES_PER_GROUP_MAX]; /**< 组内各条任务的编号 */
    uint8_t task_count;                   /**< 组内任务条数 */
    uint8_t type_mask;                    /**< 组内出现过的任务类型（位掩码） */
    uint8_t state_mask;                   /**< 组内出现过的任务状态（位掩码） */
    char title[TASK_TITLE_MAX];           /**< 组标题 */
    char source[TASK_SOURCE_MAX];         /**< 组来源 */
} task_group_t;

/**
 * @brief 任务栏队列里的一张卡片（一条用户需求）。
 *
 * **任务栏就是一个队列** —— 最多装 `TASK_GROUP_MAX` 张卡片：
 *   - 新需求从**队尾**进来；
 *   - 删掉中间一张，后面的**往前挪一格**；
 *   - 队列满了就**拒绝新建**（不会悄悄挤掉老的）。
 */
typedef struct {
    uint32_t group_id;                    /**< 组号（存储标识，单调递增不复用） */
    uint32_t task_ids[TASK_RULES_PER_GROUP_MAX]; /**< 卡片底下挂的规则编号 */
    uint32_t pos;                         /**< 位置号（越大越靠前）；替换任务时继承旧的 */
    uint8_t task_count;                   /**< 挂了几条规则 */
    char title[TASK_TITLE_MAX];           /**< 需求名 */
    char source[TASK_SOURCE_MAX];         /**< 用户当初的原话 */
} task_card_t;

/* ------------------------------------------------------------------ */
/* 队列                                                                */
/* ------------------------------------------------------------------ */

/** 队列里现在有几张卡片（= 任务栏里有几条需求）。 */
int task_queue_count(void);

/** 取队列里的第 index 张卡片（index 从 0 起）。 */
esp_err_t task_queue_at(int index, task_card_t *out);

/** 从队尾放进一张卡片。队列满了返回 `ESP_ERR_NO_MEM`。 */
esp_err_t task_queue_push(const task_card_t *card);

/** 把队列里第 index 张卡片抽掉，后面的往前挪一格。 */
esp_err_t task_queue_remove(int index);

/** 队列里第 index 张卡片的组号（序号 1 起 = index+1）。 */
uint32_t task_queue_group_id(int index);

/** 取需求组列表（一次只搬一个组 —— 组里带着标题和来源，几十个一起搬会撑爆调用方的栈）。 */
esp_err_t task_group_at(int index, task_group_t *out);

/** 当前的需求组个数。 */
int task_group_count(void);

/**
 * @brief 需求组在任务栏里的**序号**（1 起）。
 *
 * 序号就是**位置** —— 任务栏从上往下第几张卡片。删掉中间一个，后面的序号往前挪。
 */
int task_group_seq_of(uint32_t group_id);

/** 按序号取组号。 */
esp_err_t task_group_id_at(int seq, uint32_t *out_gid);

/** 暂停 / 恢复一条任务。 */
esp_err_t task_set_paused(uint32_t id, bool paused);

/**
 * @brief 到点执行的宽限（秒）：过了点这么多秒内还算「匹配上了」。
 */
#define TASK_DUE_GRACE_SEC 60

/**
 * @brief 到点核对：**年月日时分秒都对上了**才算到点。
 *
 * 除了「now >= due_at」，还要看**是不是同一天**、**迟了多久**：
 * 只看前者的话，设备关机一夜再开机会把昨天该做的任务今天补做一遍。
 */
bool task_due_matched(const task_t *t, int64_t now, int64_t *out_diff);

/**
 * @brief 排下一次到期时刻。
 *
 * 「每天几点」按时刻精确排；「每隔N分钟」按间隔排。
 */
int64_t task_next_due(const task_t *t, int64_t now);

/** 当前任务条数（含已完成与暂停的）。 */
int task_count(void);

/** 任务栏里现在有没有互相打架的任务。 */
bool task_has_conflict(void);

/**
 * @brief 列出互相打架的需求对，输出它们的**任务栏序号**（1 起）。
 */
int task_conflict_pairs(int *out_a, int *out_b, int max_pairs);

/**
 * @brief 把任务栏里所有冲突说成人话（给会话提醒用）。
 */
int task_conflict_report(char *out, size_t len);

/** 取一条任务。 */
esp_err_t task_get(uint32_t id, task_t *out);

/** 取表里第 index 条任务（按表里的顺序）。 */
esp_err_t task_get_at(int index, task_t *out);

/** 取任务列表。 */
int task_list(task_t *out, int max);

/** 把任务列表写成一串文字（给模型看）。 */
int task_describe(char *out, size_t len);

/** 任务类型的中文名。 */
const char *task_type_name(uint8_t type);

/** 任务状态的中文名。 */
const char *task_state_name(uint8_t state);

/** 任务动作的中文名。 */
const char *task_act_name(uint8_t act);

/**
 * @brief 任务动作的机器可读标识（zone / power / target / mode / remind）。
 *
 * 网页按它判断该显示什么，不去比对中文 —— 后端把文案改了前端也不会坏。
 */
const char *task_act_kind(uint8_t act);

/** 条件源的中文名（如「温室3 温度」）。 */
const char * task_cond_src_name(uint8_t src);

/** 注册「任务执行完」的通知回调（agent 层注册，用来往会话里冒一条）。 */
void task_set_notify_cb(task_notify_cb_t cb, void *ctx);

/** 注册墙钟时间源（上层注入，通常是校时后的时间）。 */
void task_set_now_cb(task_now_cb_t cb);

#ifdef __cplusplus
}
#endif
