/*
 * bemfa_mqtt —— 巴法云 MQTT 实现
 */

#include <string.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_event.h"
#include "bemfa_mqtt.h"
#include "mqtt_client.h"   /* espressif/mqtt 组件的头（该组件把 esp_mqtt_client.h 改名了） */

#define TAG "mqtt"

#define MQTT_BUFFER_SIZE   1024
#define MQTT_RECONNECT_MS  10000

static esp_mqtt_client_handle_t s_client;
static bool s_started;
static bool s_connected;
static char s_topic[64];

/* 一并订阅的数据主题（巴法云靠订阅把设备标记为在线） */
#define MAX_DATA_TOPICS 8
static const char *s_data_topics[MAX_DATA_TOPICS];
static int s_data_topic_count;

/* 云端下发消息暂存 */
static char s_last_cmd[128];
static uint32_t s_cmd_seq;

/* 下行报文回调 */
static bemfa_cmd_handler_t s_cmd_handler;
static void *s_cmd_ctx;

void bemfa_mqtt_set_command_handler(bemfa_cmd_handler_t handler, void *ctx)
{
    s_cmd_handler = handler;
    s_cmd_ctx = ctx;
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch (id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "已连接巴法云");
        /* 巴法云要求连接后主动订阅主题，控制台才会把设备显示为在线 */
        esp_mqtt_client_subscribe(s_client, s_topic, 1);
        ESP_LOGI(TAG, "已订阅 %s", s_topic);
        for (int i = 0; i < s_data_topic_count; i++) {
            esp_mqtt_client_subscribe(s_client, s_data_topics[i], 1);
        }
        if (s_data_topic_count > 0) {
            ESP_LOGI(TAG, "已订阅 %d 个数据主题", s_data_topic_count);
        }
        break;

    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "与巴法云断开");
        break;

    case MQTT_EVENT_DATA:
        if (event->current_data_offset == 0) {
            s_last_cmd[0] = '\0';
        }
        if (event->data_len > 0 &&
            event->current_data_offset + event->data_len < sizeof(s_last_cmd)) {
            memcpy(s_last_cmd + event->current_data_offset,
                   event->data, event->data_len);
            s_last_cmd[event->current_data_offset + event->data_len] = '\0';
        }
        if (event->current_data_offset + event->data_len == event->total_data_len) {
            /* 原样打印：巴法云 APP 的控制协议要靠这个抓出来 */
            char topic[64] = { 0 };
            if (event->topic_len > 0 && event->topic_len < sizeof(topic)) {
                memcpy(topic, event->topic, event->topic_len);
            }
            char hex[sizeof(s_last_cmd) * 2 + 1];
            const uint8_t *raw = (const uint8_t *)s_last_cmd;
            size_t len = strnlen(s_last_cmd, sizeof(s_last_cmd) - 1);
            for (size_t i = 0; i < len; i++) {
                snprintf(hex + i * 2, 3, "%02X", raw[i]);
            }
            ESP_LOGI(TAG, "收到 #%u [%s] len=%u 原文=[%s] 十六进制=%s",
                     ++s_cmd_seq, topic, (unsigned)len, s_last_cmd, hex);
            if (s_cmd_handler) {
                s_cmd_handler(topic, s_last_cmd, s_cmd_ctx);
            }
        }
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT 错误");
        break;

    default:
        break;
    }
}

esp_err_t bemfa_mqtt_start(const bemfa_config_t *cfg)
{
    if (cfg == NULL || cfg->topic == NULL || cfg->topic[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    /* 幂等：WiFi 断线重连后 on_wifi_state 会再次调进来。
     * 再建一个客户端的话，旧客户端的任务还在跑，两个相同 client_id 的连接
     * 会互相把对方踢下线。客户端自带重连（MQTT_RECONNECT_MS），这里直接复用。 */
    if (s_started) {
        ESP_LOGI(TAG, "MQTT 客户端已在运行，等待其自动重连");
        return ESP_OK;
    }

    snprintf(s_topic, sizeof(s_topic), "%s", cfg->topic);

    s_data_topic_count = 0;
    if (cfg->data_topics && cfg->data_topic_count > 0) {
        int n = cfg->data_topic_count;
        if (n > MAX_DATA_TOPICS) {
            n = MAX_DATA_TOPICS;
            ESP_LOGW(TAG, "数据主题过多，只订阅前 %d 个", n);
        }
        for (int i = 0; i < n; i++) {
            if (cfg->data_topics[i] && cfg->data_topics[i][0]) {
                s_data_topics[s_data_topic_count++] = cfg->data_topics[i];
            }
        }
    }

    char broker[64] = "bemfa.com";
    uint16_t port = 9501;
    if (cfg->broker && cfg->broker[0]) {
        snprintf(broker, sizeof(broker), "%s", cfg->broker);
    }
    if (cfg->port) {
        port = cfg->port;
    }

    /* 巴法云以私钥作为 ClientID 识别设备，没有私钥只能用主题名顶替 */
    const char *client_id = (cfg->client_id && cfg->client_id[0]) ? cfg->client_id : cfg->topic;

    ESP_LOGI(TAG, "连接巴法云 %s:%d，主题 %s", broker, port, s_topic);

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = NULL,   /* 下面用 hostname/port 填 */
        .credentials.client_id = client_id,
        .session.keepalive = 60,
        .network.timeout_ms = 10000,
        .buffer.size = MQTT_BUFFER_SIZE,
        .buffer.out_size = MQTT_BUFFER_SIZE,
    };

    /* Broker 地址 */
    char uri[96];
    snprintf(uri, sizeof(uri), "mqtt://%s:%d", broker, port);
    mqtt_cfg.broker.address.uri = uri;

    if (cfg->username && cfg->username[0]) {
        mqtt_cfg.credentials.username = cfg->username;
    }
    if (cfg->password && cfg->password[0]) {
        mqtt_cfg.credentials.authentication.password = cfg->password;
    }

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "mqtt 客户端创建失败");
        return ESP_FAIL;
    }

    /* 新版组件的 API 是一次注册一个事件 */
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_CONNECTED, mqtt_event_handler, NULL);
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_DISCONNECTED, mqtt_event_handler, NULL);
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_DATA, mqtt_event_handler, NULL);
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_ERROR, mqtt_event_handler, NULL);

    esp_err_t err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt 启动失败: %s", esp_err_to_name(err));
        return err;
    }
    s_started = true;
    return ESP_OK;
}

bool bemfa_mqtt_is_connected(void)
{
    return s_connected;
}

esp_err_t bemfa_mqtt_publish_to(const char *topic, const char *payload)
{
    if (!s_connected || s_client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (topic == NULL || topic[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    /* 上报走 "<主题名>/up"：只更新云端数据展示，不推给订阅者，杜绝自收自发 */
    char full[80];
    snprintf(full, sizeof(full), "%s/up", topic);

    /* 必须用 QoS 0：巴法云的 broker 对 QoS 1 的 PUBLISH 从不回 PUBACK，
       客户端会反复重发并在 30 秒后过期丢弃。 */
    int ret = esp_mqtt_client_publish(s_client, full, payload, 0, 0, 0);
    if (ret < 0) {
        ESP_LOGE(TAG, "发布到 %s 失败: %d", full, ret);
        return ESP_FAIL;
    }
    return ESP_OK;
}
