/*
 * device_id —— 设备编号（每台设备唯一）
 *
 * 编号由产线在烧录时写进 NVS（命名空间 mzt_dev 的键 num），固件只读。
 * 本组件**刻意不提供任何写入接口**：编号是设备身份，改它只能重新烧录，
 * 这样网页与云端都不可能把它改掉。
 *
 * 编号规则：1~8 位纯数字，前导零保留（"01" 就是 "01"，不会被当成 1）。
 * 不合规的内容（空串、超长、含非数字）一律视为「未烧录」，不猜、不修正。
 *
 * 与恢复出厂的关系：编号属于设备身份，`factory_reset` **不擦**它，
 * 与阿里云三元组（mzt_aliyun）同待遇。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 编号最大位数（不含结尾的 '\0'） */
#define DEVICE_ID_MAX_LEN 8

/** 配网热点名前缀；实际热点名 = 前缀 + '-' + 编号 */
#define DEVICE_ID_SSID_PREFIX "multi-zone-thermo"

/** 存放热点名的缓冲区大小：SSID 上限 32 字节 + 结尾 '\0' */
#define DEVICE_ID_SSID_MAX 33

/**
 * 初始化：把设备编号从 NVS 读进内存。
 *
 * 内部会自己调一次 nvs_flash_init（重复调用是安全的），因此不依赖调用顺序，
 * 只要在第一次用 device_id_get() / device_id_build_ssid() 之前调用即可。
 *
 * @return
 *   - ESP_OK    已读出合法编号，或确认「没有编号」（后者会打一条 ESP_LOGW）
 *   - ESP_ERR_* NVS 本身初始化失败
 *
 * 注意：**没有编号不算错误**。设备照常工作，只是热点名不带后缀、屏幕显示 "--"，
 * 让产线漏写能被当场看出来，而不是悄悄跟别的设备撞名。
 */
esp_err_t device_id_init(void);

/** 编号是否已烧录且合法 */
bool device_id_is_set(void);

/**
 * 取设备编号。
 *
 * @return 内部缓冲的编号字符串，**不要释放、不要修改**；未烧录时返回空串 ""
 */
const char *device_id_get(void);

/**
 * 拼出这台设备的配网热点名。
 *
 * 已烧录编号 → "multi-zone-thermo-01"；未烧录 → "multi-zone-thermo"（只有前缀）。
 * 最长 18 + 1 + 8 = 27 字节，在 SSID 32 字节上限内；仍按 out_len 截断以防万一。
 *
 * @param out      输出缓冲区
 * @param out_len  缓冲区大小，含结尾 '\0'
 */
void device_id_build_ssid(char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
