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
static bool s_connected;
static char s_topic[64];

/* 云端下发消息暂存 */
static char s_last_cmd[128];

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch (id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "已连接巴法云");
        /* 订阅下发指令通道 */
        char sub[80];
        snprintf(sub, sizeof(sub), "%s/set", s_topic);
        esp_mqtt_client_subscribe(s_client, sub, 1);
        ESP_LOGI(TAG, "已订阅 %s", sub);
        break;

    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "与巴法云断开");
        break;

    case MQTT_EVENT_DATA:
        if (event->topic_len && event->total_data_len > 0) {
            size_t n = event->total_data_len;
            if (n >= sizeof(s_last_cmd)) {
                n = sizeof(s_last_cmd) - 1;
            }
            memcpy(s_last_cmd, event->data, n);
            s_last_cmd[n] = '\0';
            ESP_LOGI(TAG, "收到云端指令: %s", s_last_cmd);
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
    snprintf(s_topic, sizeof(s_topic), "%s", cfg->topic);

    char broker[64] = "bemfa.com";
    uint16_t port = 9501;
    if (cfg->broker && cfg->broker[0]) {
        snprintf(broker, sizeof(broker), "%s", cfg->broker);
    }
    if (cfg->port) {
        port = cfg->port;
    }

    ESP_LOGI(TAG, "连接巴法云 %s:%d，主题 %s", broker, port, s_topic);

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = NULL,   /* 下面用 hostname/port 填 */
        .credentials.client_id = s_topic,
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
    return ESP_OK;
}

bool bemfa_mqtt_is_connected(void)
{
    return s_connected;
}

esp_err_t bemfa_mqtt_publish(const char *payload)
{
    if (!s_connected || s_client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* 巴法云设备上报：publish 到主题名本身 */
    return esp_mqtt_client_publish(s_client, s_topic, payload, 0, 1, 0);
}
