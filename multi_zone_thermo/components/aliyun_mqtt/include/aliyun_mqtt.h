/*
 * aliyun_mqtt —— 阿里云物联网平台（Alink 协议）MQTT 接入
 *
 * 阿里云接入的三条硬规矩：
 *   - CONNECT 必须带签名：password = HMAC-SHA256(deviceSecret, 签名原文) 的小写 hex。
 *     签名原文 = "clientId" + <productKey.deviceName> + "deviceName" + <deviceName>
 *              + "productKey" + <productKey> + "timestamp" + <毫秒时间戳>
 *     参数名按字母序参与拼接，顺序不能改。
 *   - clientId 必须是 "<pk>.<dn>|securemode=<2|3>,signmethod=hmacsha256,timestamp=<ts>|"
 *     首尾的竖线不能少，否则 broker 直接拒（CONNACK 4/5）。
 *   - timestamp 参与签名，因此签名会「过期」。本组件关掉客户端自带的自动重连，
 *     改由 aliyun_mqtt_ensure_connected() 重建客户端并重新签名。
 *
 * topic 全部在 /sys/<pk>/<dn>/thing/ 命名空间里，broker 不接受命名空间以外的 topic。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** ProductKey 最长 32 字符，DeviceName 最长 32 字符，DeviceSecret 最长 64 字符 */
#define ALIYUN_PK_MAX  32
#define ALIYUN_DN_MAX  32
#define ALIYUN_DS_MAX  64

/** 阿里云设备三元组 */
typedef struct {
    char product_key[ALIYUN_PK_MAX + 1];
    char device_name[ALIYUN_DN_MAX + 1];
    char device_secret[ALIYUN_DS_MAX + 1];
} aliyun_credentials_t;

/** 接入参数（连接方式；设备三元组从 NVS 取，不在这里传） */
typedef struct {
    const char *host;            /**< broker 域名，如 iot-xxx.mqtt.iothub.aliyuncs.com */
    uint16_t    port;            /**< 端口，明文 1883 / TLS 8883 */
    bool        use_tls;         /**< true 走 TLS */
    int         securemode;      /**< 2 = TLS 直连，3 = 明文 TCP 直连 */
} aliyun_mqtt_config_t;

/**
 * 云端下行报文回调。
 * @param payload     完整报文（以 '\0' 结尾）
 * @param payload_len 报文长度
 */
typedef void (*aliyun_cmd_handler_t)(const char *payload, int payload_len, void *ctx);

/**
 * 注册云端下行报文的回调。收到完整报文时调用一次。
 *
 * @param handler 回调函数，传 NULL 取消
 * @param ctx     回调上下文，原样传回
 */
void aliyun_mqtt_set_command_handler(aliyun_cmd_handler_t handler, void *ctx);

/**
 * 启动 MQTT 接入。会立即建立第一次连接。
 *
 * @param cfg 接入参数，函数内部会拷一份，调用方可以释放
 * @return ESP_OK 成功
 */
esp_err_t aliyun_mqtt_start(const aliyun_mqtt_config_t *cfg);

/**
 * 停止并释放 MQTT 客户端。
 */
void aliyun_mqtt_stop(void);

/**
 * 用最新配置与凭据重建连接。
 *
 * 设置页改完三元组后调用：断开当前连接，ensure_connected() 会在下一次调用时
 * 重新从 NVS 读凭据并重建 —— 三元组改了不用重启设备。
 */
void aliyun_mqtt_reconnect(void);

/**
 * 保持连接：未连接就建立连接，已断开就重建并重新签名。
 *
 * 主循环每几秒调一次即可。签名带时间戳，必须每次重建都重新算，
 * 所以这里关掉了客户端自带的自动重连。
 */
void aliyun_mqtt_ensure_connected(void);

/**
 * 当前是否与阿里云保持连接。
 *
 * @return true 已连接
 */
bool aliyun_mqtt_is_connected(void);

/**
 * 上报一组物模型属性。
 *
 * 报文形如 {"id":"1","version":"1.0","method":"thing.property.post","params":{...}}
 * 整个设备的所有属性打包成一条发，不要一个属性一条 —— 云端对单设备上报有频率限制。
 *
 * @param params_json params 部分的内容，如 "{\"temp1\":24.7}"，不含外层花括号
 * @param len          params_json 长度
 * @return ESP_OK 成功；未连接返回 ESP_ERR_INVALID_STATE
 */
esp_err_t aliyun_mqtt_publish_property(const char *params_json, int len);

/**
 * 用指定的报文 id 上报属性。
 *
 * 回读云端下发的属性时用：id 与请求一致，云端才能把这次设置认成「已生效」。
 *
 * @param msg_id      报文 id，传 NULL 或空串则自动生成
 * @param params_json params 部分的内容
 * @param len         params_json 长度
 * @return ESP_OK 成功；未连接返回 ESP_ERR_INVALID_STATE
 */
esp_err_t aliyun_mqtt_reply_property(const char *msg_id, const char *params_json, int len);

/**
 * 按阿里云规则计算 password（签名）。
 *
 * 单独暴露出来是为了能在主机上用同一套算法做自检，避免固件里签名算错却查不出来。
 *
 * @param out_hex      输出，小写 hex 字符串，需留出 65 字节
 * @param out_len      输出缓冲区长度
 * @param product_key  产品标识
 * @param device_name  设备名
 * @param device_secret 设备密钥
 * @param timestamp_ms 毫秒时间戳，必须与 clientId 里的一致
 * @return ESP_OK 成功
 */
esp_err_t aliyun_sign_password(char *out_hex, size_t out_len,
                                const char *product_key,
                                const char *device_name,
                                const char *device_secret,
                                int64_t timestamp_ms);

/**
 * 拼出带扩展参数的 clientId。
 *
 * @param out        输出缓冲区
 * @param out_len    输出缓冲区长度
 * @param securemode 直连模式，2 = TLS，3 = 明文 TCP
 * @return ESP_OK 成功
 */
esp_err_t aliyun_build_client_id(char *out, size_t out_len,
                                  const char *product_key,
                                  const char *device_name,
                                  int securemode,
                                  int64_t timestamp_ms);

/**
 * 从 NVS 读取设备三元组。
 *
 * @param out 输出
 * @return ESP_OK 成功；未配置返回 ESP_ERR_NOT_FOUND
 */
esp_err_t aliyun_credentials_load(aliyun_credentials_t *out);

/**
 * 把设备三元组写进 NVS。
 *
 * @param in 输入
 * @return ESP_OK 成功
 */
esp_err_t aliyun_credentials_save(const aliyun_credentials_t *in);

/**
 * 三元组是否填全了。
 *
 * @param c 三元组
 * @return true 三个字段都非空
 */
bool aliyun_credentials_valid(const aliyun_credentials_t *c);

#ifdef __cplusplus
}
#endif
