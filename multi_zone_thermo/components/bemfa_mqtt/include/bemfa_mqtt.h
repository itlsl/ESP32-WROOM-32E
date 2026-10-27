/*
 * bemfa_mqtt —— 巴法云（Bemfa）MQTT 接入
 *
 * 巴法云要点：
 *   - 服务器 bemfa.com:9501（TLS 用 9503）
 *   - ClientID = 用户在控制台创建的主题（私钥），用户名密码可留空
 *   - 设备上报：publish 到 topic "<主题名>"，内容为数据
 *   - 云端下发：publish 到 topic "<主题名>/set"，设备需订阅 "<主题名>/set"
 *   - 支持 QoS 0/1，不支持 QoS 2
 *
 * 组件名不叫 mqtt_client 是为了避开与 espressif/mqtt 组件的 mqtt_client.h 撞名。
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 巴法云连接参数 */
typedef struct {
    const char *topic;       /**< 主题名（同时作为 MQTT ClientID），如 "mzt_thermo01" */
    const char *broker;      /**< 服务器地址，默认 bemfa.com */
    uint16_t    port;        /**< 端口，默认 9501 */
    const char *username;    /**< 用户名，可为 NULL（巴法云不强制） */
    const char *password;    /**< 密码，可为 NULL */
} bemfa_config_t;

/**
 * 启动 MQTT 客户端并连接巴法云。
 * @param cfg 连接参数
 */
esp_err_t bemfa_mqtt_start(const bemfa_config_t *cfg);

/** 是否已连接 */
bool bemfa_mqtt_is_connected(void);

/**
 * 上报一条数据（QoS 1）。
 * @param payload 内容，例如 "t1=25.3,t2=26.1"
 */
esp_err_t bemfa_mqtt_publish(const char *payload);

#ifdef __cplusplus
}
#endif
