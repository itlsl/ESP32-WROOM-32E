/*
 * device_id —— 设备编号（每台设备唯一，产线烧录时写入 NVS）
 *
 * 只读：对外没有写入接口，编号只能靠产线重新烧录 NVS 分区来改。
 * 详见 include/device_id.h 的说明。
 */

#include <string.h>
#include <stdio.h>

#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "device_id.h"

#define TAG "device_id"

/* 单独命名空间，与其它模块的 NVS 数据隔离 */
#define NVS_NAMESPACE  "mzt_dev"
#define NVS_KEY_NUM    "num"

static char s_num[DEVICE_ID_MAX_LEN + 1] = "";   /* 未烧录时保持空串 */

/**
 * 编号是否合规：1~DEVICE_ID_MAX_LEN 个字符，且全是 0-9。
 * 前导零是允许的 —— 机壳上贴的是 "01" 就得显示 "01"。
 */
static bool is_valid_num(const char *s)
{
    size_t len = strlen(s);
    if (len == 0 || len > DEVICE_ID_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

esp_err_t device_id_init(void)
{
    s_num[0] = '\0';

    /* 重复调用 nvs_flash_init 是安全的，这里自己调一次，调用方就不用关心顺序 */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* 与项目其它组件一致：分区写满或版本不兼容时擦掉重来 */
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS 初始化失败: %s", esp_err_to_name(err));
        return err;
    }

    nvs_handle_t h;
    err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS 里没有设备编号（%s）：热点名不带后缀，产线烧录时漏写？",
                 esp_err_to_name(err));
        return ESP_OK;
    }

    /* 缓冲区给满 DEVICE_ID_MAX_LEN + 1：存的值更长时 nvs_get_str 会返回
       ESP_ERR_NVS_INVALID_LENGTH，正好落到下面的「不合规」分支。 */
    char buf[DEVICE_ID_MAX_LEN + 1] = "";
    size_t len = sizeof(buf);
    err = nvs_get_str(h, NVS_KEY_NUM, buf, &len);
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "读取设备编号失败（%s）：热点名不带后缀", esp_err_to_name(err));
        return ESP_OK;
    }

    if (!is_valid_num(buf)) {
        ESP_LOGW(TAG, "设备编号「%s」不合规（要 1~%d 位纯数字）：按未烧录处理",
                 buf, DEVICE_ID_MAX_LEN);
        return ESP_OK;
    }

    snprintf(s_num, sizeof(s_num), "%s", buf);
    ESP_LOGI(TAG, "设备编号 %s，热点名 %s-%s", s_num, DEVICE_ID_SSID_PREFIX, s_num);
    return ESP_OK;
}

bool device_id_is_set(void)
{
    return s_num[0] != '\0';
}

const char *device_id_get(void)
{
    return s_num;
}

void device_id_build_ssid(char *out, size_t out_len)
{
    if (s_num[0] == '\0') {
        snprintf(out, out_len, "%s", DEVICE_ID_SSID_PREFIX);
    } else {
        snprintf(out, out_len, "%s-%s", DEVICE_ID_SSID_PREFIX, s_num);
    }
}
