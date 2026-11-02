/*
 * scheduler —— 定时任务与网络对时
 *
 * 定时任务的语义与云端 App 的「定时设置」一致：
 * 到点把**整机温控**打开或关闭，重复方式为每天或指定星期。
 *
 * 设备本身没有 RTC，时间来自 SNTP：联网后由 scheduler_time_start() 发起对时，
 * 没对上时间之前定时任务不执行（宁可不做，也不能在错误的时间上误动作）。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 最多能存多少条定时任务 */
#define SCHED_MAX_TASKS 8

/** 星期位掩码：bit0=周日, bit1=周一, …, bit6=周六 */
#define SCHED_DAY_SUN (1 << 0)
#define SCHED_DAY_MON (1 << 1)
#define SCHED_DAY_TUE (1 << 2)
#define SCHED_DAY_WED (1 << 3)
#define SCHED_DAY_THU (1 << 4)
#define SCHED_DAY_FRI (1 << 5)
#define SCHED_DAY_SAT (1 << 6)

/** 每天都执行 */
#define SCHED_DAILY  (SCHED_DAY_SUN | SCHED_DAY_MON | SCHED_DAY_TUE | SCHED_DAY_WED | \
                      SCHED_DAY_THU | SCHED_DAY_FRI | SCHED_DAY_SAT)

/** 一条定时任务 */
typedef struct {
    bool    on;       /**< true=到点开机，false=到点关机 */
    uint8_t hour;     /**< 触发时刻的小时（0~23） */
    uint8_t minute;   /**< 触发时刻的分钟（0~59） */
    uint8_t second;   /**< 触发时刻的秒（0~59） */
    uint8_t days;     /**< 星期位掩码，SCHED_DAILY 表示每天 */
    bool    enabled;  /**< 是否启用 */
} sched_task_t;

/**
 * 初始化：从 NVS 恢复定时任务，并起每秒一次的检查任务。
 *
 * @return ESP_OK 成功
 */
esp_err_t scheduler_init(void);

/**
 * 发起 SNTP 对时（联网后调用）。
 *
 * 时区固定为北京时间（UTC+8）。用两台服务器做容错。
 * 重复调用安全：已经初始化过就直接返回。
 */
void scheduler_time_start(void);

/**
 * 当前系统时间是否已对上。
 *
 * @return true 表示时间可信（已过 SNTP 同步），定时任务此时才会执行
 */
bool scheduler_time_valid(void);

/**
 * 取当前本地时间。
 *
 * @param out 输出的年月日时分秒；时间没对上时全部填 0
 */
void scheduler_get_time(int *year, int *mon, int *day,
                        int *hour, int *min, int *sec);

/**
 * 复制全部定时任务。
 *
 * @param out  输出数组
 * @param max  数组容量
 * @return 实际复制的条数
 */
int scheduler_get_tasks(sched_task_t *out, int max);

/**
 * 追加一条定时任务，参数不合法或已满时返回错误。
 *
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 参数非法；ESP_ERR_NO_MEM 已满
 */
esp_err_t scheduler_add_task(const sched_task_t *task);

/**
 * 删除一条定时任务。
 *
 * @param index 任务序号（0 ~ scheduler_task_count()-1）
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 序号越界
 */
esp_err_t scheduler_remove_task(int index);

/**
 * 启用或停用一条定时任务。
 *
 * @param index   任务序号
 * @param enabled true 启用，false 停用
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 序号越界
 */
esp_err_t scheduler_set_enabled(int index, bool enabled);

/**
 * 按序号覆盖一条定时任务。
 *
 * @param index 任务序号
 * @param task  新的任务内容
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 序号越界或内容不合法
 */
esp_err_t scheduler_update_task(int index, const sched_task_t *task);

/**
 * 整体替换定时表。
 *
 * 云端下发的是一整张表，不是逐条增量，所以需要一次性覆盖。
 * 先整体校验，有一条不合法就整批拒绝 —— 宁可云端那边显示「设置失败」重发，
 * 也不能让一半生效一半不生效。
 *
 * @param tasks 新的任务数组
 * @param count 任务条数，0 表示清空定时表
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 参数非法；ESP_ERR_NO_MEM 条数超上限
 */
esp_err_t scheduler_replace_all(const sched_task_t *tasks, int count);

#ifdef __cplusplus
}
#endif
