/*
 * scheduler —— 定时任务与网络对时
 *
 * 定时任务的语义与云端 App 的「定时设置」一致：
 * 到点把**整机温控**打开或关闭，重复方式为每天或指定星期。
 *
 * 时间来源有两层：
 *  1. 联网后由 scheduler_time_start() 发起 SNTP 对时。对时那一刻，准确时间被写进
 *     芯片 RTC 寄存器（RTC 域复位保留、只有掉电才归零）。
 *  2. 之后系统时间 = RTC 里的基准时刻 + RTC 计数器走过的秒数。断网、复位重启都照走不误。
 *
 * 所以定时任务不依赖网络：只要 RTC 里有过一次对时，之后断网也照常执行。
 * 掉电后首次上电、且联网对时之前，时间是 1970 年，此时定时任务不执行
 * （宁可不做，也不能在错误的时间上误动作）。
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
 * 当前系统时间是否可用（不要求联网）。
 *
 * 判据是「年份晚于 2000」：SNTP 对过时后时间就存在芯片 RTC 里，断网、复位重启都保留；
 * 只有掉电后首次上电才会退回 1970。
 *
 * @return true 表示时间可用，定时任务此时才会执行
 */
bool scheduler_time_valid(void);

/**
 * 本次开机以来是否成功做过 SNTP 对时。
 *
 * 比 scheduler_time_valid() 严格：用于对时间精度敏感的场景（阿里云 MQTT 的签名
 * 时间戳就取系统时间，用漂移过的时间签名会被云端拒绝），避免网络恢复瞬间
 * 抢在 SNTP 对时之前连上去。
 *
 * @return true 表示本次开机已 SNTP 同步成功
 */
bool scheduler_time_synced(void);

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
