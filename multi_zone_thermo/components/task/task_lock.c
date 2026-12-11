/**
 * @file task_lock.c
 * @brief 任务表的互斥锁（固件侧）。
 *
 * 任务表会被三个地方同时碰：调度线程（每秒扫一遍）、web 线程（用户在网页上
 * 改任务）、agent 线程（模型建/改任务）。没有保护的话，
 * 调度线程正遍历到第 5 条时 web 线程把第 3 条删了，memmove 把后面的整体左移，
 * 调度线程接着读到的就是半条任务（id 是旧的、标题是新的）。
 *
 * 锁用**递归互斥锁**：task_delete_group / task_clear_all / task_modify_group
 * 这些函数内部会再调 task_delete，普通锁会自己把自己锁死。
 * 递归锁还有优先级继承 —— 会话线程（优先级 5）拿着锁时，调度线程（优先级 3）
 * 不会把它顶下去，锁释放后调度线程接着走，不会丢调度。
 *
 * 静态分配：句柄在 BSS 里，不占堆（这台设备的堆只剩一百来 KB，
 * 而且 TLS 握手需要十几 KB 连续块，能省一点是一点）。
 *
 * 主机单元测试用 test/stub_lock.c 的空实现顶替（那边没有 FreeRTOS）。
 */
#include "task_internal.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static StaticSemaphore_t s_lock_storage;
static SemaphoreHandle_t s_lock;

/**
 * @brief 锁的持有者与嵌套层数。
 *
 * 只用来回答「**是不是我在持着锁**」——别的线程拿着锁时，
 * 本线程调 task_notify 是安全的（只是等一下），不能误拦。
 *
 * **必须用线程局部存储（`__thread`）**：这两个变量记录的是
 * 「**本线程**持有了几层锁」，不是「全局有几层锁」。
 * 写成普通全局变量时，线程 B 拿锁时看到 `s_depth != 0`（那是线程 A 的深度），
 * 于是不更新 `s_owner`、还把 `s_depth` 加到 2；B 放锁时减回 1，
 * `s_owner` 永远清不掉。此后 `task_lock_held_by_me()` 在 A 线程里
 * 也会判成 false —— 误判方向是**漏拦**，拦不住「持锁发通知」那条死锁路径。
 */
static __thread TaskHandle_t s_owner;
static __thread int s_depth;

/** 建锁。必须在任何线程碰任务表之前调（task_init 里第一件事）。 */
void task_lock_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateRecursiveMutexStatic(&s_lock_storage);
    }
}

/**
 * @brief 拿锁。
 *
 * 锁没建（比如 task_init 还没跑）就直接放行 —— 宁可没有保护，
 * 也不能在没有 FreeRTOS 的环境里崩掉。
 */
void task_lock(void)
{
    if (s_lock == NULL) {
        return;
    }
    if (s_depth == 0) {
        s_owner = xTaskGetCurrentTaskHandle();
    }
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    s_depth++;
}

/** 放锁。 */
void task_unlock(void)
{
    if (s_lock == NULL) {
        return;
    }
    s_depth--;
    if (s_depth <= 0) {
        s_depth = 0;
        s_owner = NULL;
    }
    xSemaphoreGiveRecursive(s_lock);
}

/**
 * @brief 现在这把锁是不是**本线程**持着的。
 *
 * 用来在「拿着锁发通知」之前拦一道 —— 那会与会话线程形成 ABBA 死锁
 * （会话线程的顺序是「会话锁 → 任务表锁」，反过来就死）。
 */
bool task_lock_held_by_me(void)
{
    if (s_depth == 0) {
        return false;
    }
    return s_owner == xTaskGetCurrentTaskHandle();
}
