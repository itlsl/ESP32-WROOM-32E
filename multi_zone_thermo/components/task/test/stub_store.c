/**
 * @file stub_store.c
 * @brief 主机测试用的替身：存储层只记账不碰 flash，条件源返回固定值。
 *
 * task.c 里 task_check() 要调 task_cond_is_humidity()（在 task_sched.c 里，
 * 那边依赖 zone_ctrl / sht4x），主机上编不了 —— 这里给一个等价的替身。
 */
#include "task_internal.h"

static int s_saved;
static int s_removed;
static int s_erased;

/** 测试里可以改的条件源读数。 */
static float s_cond_value = 25.0f;
static bool s_cond_ok = true;

void stub_store_reset(void)
{
    s_saved = 0;
    s_removed = 0;
    s_erased = 0;
}

int stub_store_saved_count(void)
{
    return s_saved;
}

int stub_store_removed_count(void)
{
    return s_removed;
}

int stub_store_erased_count(void)
{
    return s_erased;
}

void stub_cond_set(float value, bool ok)
{
    s_cond_value = value;
    s_cond_ok = ok;
}

esp_err_t task_store_save(const task_t *t)
{
    (void)t;
    s_saved++;
    return ESP_OK;
}

esp_err_t task_store_remove(uint32_t id)
{
    (void)id;
    s_removed++;
    return ESP_OK;
}

esp_err_t task_store_load(task_t *out, int max, int *out_count)
{
    (void)out;
    (void)max;
    *out_count = 0;
    return ESP_OK;
}

esp_err_t task_store_erase_all(void)
{
    s_erased++;
    return ESP_OK;
}

bool task_cond_is_humidity(uint8_t src)
{
    return src == COND_SRC_ENV_HUMI;
}

bool task_cond_read(uint8_t src, float *out)
{
    (void)src;
    if (!s_cond_ok || out == NULL) {
        return false;
    }
    *out = s_cond_value;
    return true;
}
