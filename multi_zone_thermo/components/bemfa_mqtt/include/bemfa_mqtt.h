/*
 * bemfa_mqtt —— 巴法云（Bemfa）MQTT 接入
 *
 * 巴法云要点：
 *   - 服务器 mqtt.bemfa.com:9501（TLS 用 9503）
 *   - ClientID = 控制台里的「私钥」，不是主题名 —— 巴法云靠它识别设备
 *   - 设备上报：publish 到 "<主题名>/up"，内容为数据
 *   - 云端下发：向 "<主题名>" 推送，设备订阅 "<主题名>" 即可收到
 *   - 上报必须用 QoS 0：broker 对 QoS 1 的 PUBLISH 不回 PUBACK，
 *     客户端会一直重发直到消息过期
 *
 * 数据格式由主题后三位（设备类型码）决定：
 *   - 004 传感器：#温度#湿度#开关#光照#pm2.5#心率，只传温度就是 "#21"
 *   - 010 温控器：t1=25.3,t2=26.1
 * 格式不对时云端仍会存下原始字符串，但 APP 显示 0。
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
    const char *topic;       /**< 主题名，如 "vNyWrlSkl010" */
    const char *client_id;   /**< 私钥，用作 MQTT ClientID，如 "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx" */
    const char *broker;      /**< 服务器地址，默认 bemfa.com */
    uint16_t    port;        /**< 端口，默认 9501 */
    const char *username;    /**< 用户名，可为 NULL（巴法云不强制） */
    const char *password;    /**< 密码，可为 NULL */
    const char *const *data_topics; /**< 数据主题数组，会一并订阅 */
    int data_topic_count;    /**< data_topics 的个数 */
} bemfa_config_t;

/**
 * 云端下行报文回调。
 * @param topic   报文来自哪个主题
 * @param payload 报文内容（以 '\0' 结尾）
 */
typedef void (*bemfa_cmd_handler_t)(const char *topic, const char *payload, void *ctx);

/**
 * 注册云端下行报文回调。收到完整报文时会调用一次。
 */
void bemfa_mqtt_set_command_handler(bemfa_cmd_handler_t handler, void *ctx);

/**
 * 启动 MQTT 客户端并连接巴法云。
 * @param cfg 连接参数
 */
esp_err_t bemfa_mqtt_start(const bemfa_config_t *cfg);

/** 是否已连接 */
bool bemfa_mqtt_is_connected(void);

/**
 * 上报一条数据到指定主题的 "<主题名>/up"（QoS 0，只更新云端数据展示，不推给订阅者）。
 *
 * 一台设备可以对应多个巴法云主题（每个传感器通道一个），逐个上报即可。
 *
 * @param topic   目标主题名，如 "WFXu6O7me004"
 * @param payload 内容，例如 "t1=25.3"
 */
esp_err_t bemfa_mqtt_publish_to(const char *topic, const char *payload);

#ifdef __cplusplus
}
#endif
