/**
 * @file stub_lock.c
 * @brief 主机测试用的锁替身：什么也不做。
 *
 * 主机上只有一个线程在跑，没有并发可保护；真正的并发问题要在板子上看。
 * 这里只保证 task.c 的代码在主机上能编过、能跑。
 */
#include "task_internal.h"

void task_lock_init(void)
{
}

void task_lock(void)
{
}

void task_unlock(void)
{
}

bool task_lock_held_by_me(void)
{
    return false; /* 主机上没有锁 */
}
