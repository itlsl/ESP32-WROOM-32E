/**
 * @file task_internal.h
 * @brief task 组件内部接口：表与判定（task.c）、调度执行（task_sched.c）、
 *        持久化（task_store.c）三者之间用。对外接口在 taskmgr.h。
 */
#pragma once

#include "taskmgr.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- 互斥锁 */

/**
 * @brief 建任务表的锁。task_init 的第一件事。
 *
 * 用**递归**互斥锁：task_delete_group / task_clear_all / task_modify_group
 * 内部会再调 task_delete，普通锁会自己把自己锁死。
 *
 * 锁的实现放在 task_lock.c（固件）/ test/stub_lock.c（主机），
 * 这样 task.c 本身还是「纯逻辑」，能在主机上跑单元测试。
 */
void task_lock_init(void);

/** 拿锁（递归，可重入）。 */
void task_lock(void);

/** 放锁。 */
void task_unlock(void);

/**
 * @brief 现在这把锁是不是**本线程**持着的。
 *
 * 用来在「拿着锁发通知」之前拦一道 —— 那会与会话线程形成 ABBA 死锁。
 */
bool task_lock_held_by_me(void);

/* ---------------------------------------------------------------- 持久化 */

/**
 * @brief 从 NVS 把任务表读回来。读不到就是空表（不是错误）。
 *
 * 直接写进任务表本体，不另开临时数组 —— 临时数组也是几 KB 静态 BSS，
 * 白占内部 RAM。
 */
esp_err_t task_store_load(task_t *out, int max, int *out_count);

/** 写一条任务到 NVS。 */
esp_err_t task_store_save(const task_t *t);

/** 从 NVS 删掉一条任务。 */
esp_err_t task_store_remove(uint32_t id);

/** 清掉整个 NVS 命名空间（恢复出厂时用）。 */
esp_err_t task_store_erase_all(void);

/* ---------------------------------------------------------------- 调度器用 */

/**
 * @brief 任务表本体。
 */
task_t *task_table(int *max);

/** 加载完成后记账：条数与下一个编号。 */
void task_loaded(int count);

/**
 * @brief 从加载好的规则表重建任务栏队列。
 *
 * 队列本身**不落盘** —— 卡片只是「规则按需求分组后的视图」，
 * 重启后按位置号重新排一遍就出来了。
 *
 * @param loaded 加载好的规则表
 * @param count  规则条数
 */
void task_rebuild_queue(const task_t *loaded, int count);

/** 取表里第 index 条任务；没有就返回 NULL。 */
task_t *task_slot(int index);

/** 表里的条数。 */
int task_slot_count(void);

/** 任务被改过了，落盘。 */
void task_commit(uint32_t id);

/**
 * @brief 记一条「这条任务改了，要落盘」（调用方持有锁）。
 *
 * NVS 写一次要几毫秒到几十毫秒，不能拿着任务表的锁写 ——
 * 所以改动的任务编号先记下来，出了锁再由 task_flush_pending() 统一写。
 */
void task_mark_save(uint32_t id);

/**
 * @brief 记一条「这条任务没了，NVS 里也要删」（调用方持有锁）。
 */
void task_mark_remove(uint32_t id);

/**
 * @brief 把攒着的改动写进 NVS。
 *
 * **必须在没拿任务表锁的时候调**。
 */
void task_flush_pending(void);

/**
 * @brief 拷一条任务出来（加锁拷）。
 *
 * 调度线程在锁外落盘时用：先拷一份，再拿着这份去写 NVS。
 */
bool task_snapshot(uint32_t id, task_t *out);

/**
 * @brief 拷一条任务的标题出来（加锁拷）。
 */
bool task_title_of(uint32_t id, char *out, size_t len);

/**
 * @brief 删掉一条任务，但**不写 NVS**。
 *
 * 调度线程用：NVS 的删除延迟到出了锁再做。web / agent 那边直接用
 * task_delete()（它自己会写 NVS）。
 */
esp_err_t task_delete_deferred(uint32_t id);

/** 现在几点（epoch 秒）；没有墙钟时返回 -1。 */
int64_t task_now(void);

/** 下一次「几点几分」的 epoch 秒（本地时区，UTC+8）。 */
int64_t task_next_daily(int64_t now, int hour, int min);

/**
 * @brief 任务执行完了，通知一声（往会话里冒一条）。
 *
 * 通知回调由上层注册 —— task 不认识 agent，agent 也不认识 task 的实现细节。
 */
void task_notify(const char *text);

/**
 * @brief 拼一条「冲突了，谁说了算，输的那条怎么办」的提示。
 *
 * @param loser   输的那条任务的标题
 * @param winner  赢的那条任务的标题
 * @param res     撞的是哪个输出（arb_res_id_t）
 * @param dropped 输的那条是不是被删掉了
 * @param out     输出缓冲
 * @param out_len 缓冲长度
 */
void task_conflict_text(const char *loser, const char *winner, uint8_t res, bool dropped,
                        char *out, size_t out_len);

/**
 * @brief 读一个条件源的当前值。
 *
 * 条件源跨了两类传感器（6 路 NTC + SHT4x），读法不一样，
 * 所以在这里统一收口 —— 读不到就返回 false，**不猜、不当作 0**。
 *
 * @param src  条件源（cond_src_t）
 * @param out  输出值
 * @return true = 读到了；false = 传感器没接或读数无效
 */
bool task_cond_read(uint8_t src, float *out);

/**
 * @brief 这个条件源的阈值单位是℃还是 %RH（决定合法区间）。
 */
bool task_cond_is_humidity(uint8_t src);

#ifdef __cplusplus
}
#endif
