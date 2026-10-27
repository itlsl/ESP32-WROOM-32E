/*
 * multi_zone_thermo —— 多路多温区温控（ESP32-WROOM-32E）
 *
 * 硬件：
 *   - SSD1306 OLED，I2C @ SDA=GPIO21 / SCL=GPIO22，地址 0x3C
 *
 * 网络：
 *   - 配网：BLE（官方 protocomm）+ SoftAP 网页，两条路径并存
 *   - 远程：HTTP 服务（局域网）+ MQTT（巴法云）
 *
 * 温度传感器尚未接入，当前为占位数据。
 */

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "u8g2.h"
#include "esp_http_client.h"
#include "sdkconfig.h"

#include "wifi_prov.h"
#include "captive_dns.h"
#include "web_server.h"
#include "bemfa_mqtt.h"
#include "bemfa_key.h"   /* 巴法云私钥，本地私有文件，不入 git */
#include "temp_sensors.h"
#include "zone_ctrl.h"

#define TAG "mzt"

/* ---------------- OLED 参数 ---------------- */
#define I2C_BUS_PORT   0
#define PIN_NUM_SDA    21
#define PIN_NUM_SCL    22
#define OLED_HW_ADDR   0x3C
#define I2C_CLK_HZ     (400 * 1000)
#define I2C_TIMEOUT_MS 1000

/* ---------------- 业务参数 ---------------- */
#define SENSOR_SAMPLE_INTERVAL_MS 2000  /* 采样 + 温控判定 */
#define MQTT_REPORT_INTERVAL_MS  10000  /* 巴法云上报 */
#define OLED_REFRESH_INTERVAL_MS 1000

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_oled_dev;
static u8g2_t s_u8g2;
static char s_ip[16] = "0.0.0.0";
static bool s_web_started;

/* 每个温度通道对应的巴法云上报主题，顺序与 ADC 通道一致 */
static const char *const s_channel_topics[TEMP_SENSOR_COUNT] = {
    CONFIG_MZT_BEMFA_TOPIC_CH1,
    CONFIG_MZT_BEMFA_TOPIC_CH2,
    CONFIG_MZT_BEMFA_TOPIC_CH3,
    CONFIG_MZT_BEMFA_TOPIC_CH4,
    CONFIG_MZT_BEMFA_TOPIC_CH5,
    CONFIG_MZT_BEMFA_TOPIC_CH6,
};

/* ---------------- u8g2 的 I2C 回调 ---------------- */

static uint8_t u8x8_byte_i2c_cb(u8x8_t *u8x8, uint8_t msg, uint8_t arg_int, void *arg_ptr)
{
    static uint8_t buffer[132];
    static uint8_t buf_idx;

    switch (msg) {
    case U8X8_MSG_BYTE_INIT: {
        i2c_device_config_t dev_config = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = OLED_HW_ADDR,
            .scl_speed_hz = I2C_CLK_HZ,
            .scl_wait_us = 0,
            .flags.disable_ack_check = false,
        };
        if (i2c_master_bus_add_device(s_i2c_bus, &dev_config, &s_oled_dev) != ESP_OK) {
            ESP_LOGE(TAG, "OLED 设备添加失败");
            return 0;
        }
        break;
    }
    case U8X8_MSG_BYTE_START_TRANSFER:
        buf_idx = 0;
        break;
    case U8X8_MSG_BYTE_SET_DC:
        break;
    case U8X8_MSG_BYTE_SEND:
        for (size_t i = 0; i < arg_int; ++i) {
            buffer[buf_idx++] = *((uint8_t *)arg_ptr + i);
        }
        break;
    case U8X8_MSG_BYTE_END_TRANSFER:
        if (buf_idx > 0 && s_oled_dev != NULL) {
            esp_err_t err = i2c_master_transmit(s_oled_dev, buffer, buf_idx, I2C_TIMEOUT_MS);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "I2C 传输失败: %s", esp_err_to_name(err));
                return 0;
            }
        }
        break;
    default:
        return 0;
    }
    return 1;
}

static uint8_t u8x8_gpio_delay_cb(u8x8_t *u8x8, uint8_t msg, uint8_t arg_int, void *arg_ptr)
{
    switch (msg) {
    case U8X8_MSG_GPIO_AND_DELAY_INIT:
        break;
    case U8X8_MSG_DELAY_MILLI:
        vTaskDelay(pdMS_TO_TICKS(arg_int));
        break;
    case U8X8_MSG_DELAY_10MICRO:
        esp_rom_delay_us(arg_int * 10);
        break;
    case U8X8_MSG_DELAY_100NANO:
        __asm__ __volatile__("nop");
        break;
    case U8X8_MSG_DELAY_I2C:
        esp_rom_delay_us(5 / arg_int);
        break;
    case U8X8_MSG_GPIO_RESET:
        break;
    default:
        return 0;
    }
    return 1;
}

/* ---------------- 巴法云下行处理 ---------------- */

/**
 * 解析巴法云 010 温控器主题下发的报文。
 * 协议（实测抓包，与空调 005 同构）：on#模式#温度 / off
 *   模式：0 自动 2 制冷 3 制热 4 通风 5 节能
 *   温度：绝对值，APP 的 ± 按钮改的就是它
 */
static void on_bemfa_command(const char *topic, const char *payload, void *ctx)
{
    if (strcmp(payload, "off") == 0) {
        zone_ctrl_set_power(false);
        ESP_LOGI(TAG, "巴法云下发: 全部停止加热");
        return;
    }

    if (strncmp(payload, "on#", 3) != 0) {
        ESP_LOGW(TAG, "巴法云下发: 无法识别的报文 [%s]", payload);
        return;
    }

    const char *p = payload + 3;
    int mode = atoi(p);
    const char *hash = strchr(p, '#');
    float target = (hash != NULL) ? atof(hash + 1) : 0.0f;

    zone_ctrl_set_power(true);
    zone_ctrl_set_mode(mode);

    /* APP 的温度初值是 0（还没设过），0 不当作有效设定，避免把网页设的温度清掉 */
    if (target >= 1.0f) {
        zone_ctrl_set_all_targets(target);
        ESP_LOGI(TAG, "巴法云下发: 开，模式 %d，目标 %.1f℃", mode, target);
    } else {
        ESP_LOGI(TAG, "巴法云下发: 开，模式 %d，目标温度未设定（保留原值）", mode);
    }
}

/* ---------------- OLED 绘制 ---------------- */

static void oled_draw(void)
{
    char line[32];
    float temps[TEMP_SENSOR_COUNT] = { 0 };
    int n = web_server_get_temperatures(temps, TEMP_SENSOR_COUNT);

    u8g2_ClearBuffer(&s_u8g2);

    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    u8g2_DrawStr(&s_u8g2, 2, 8, "MULTI-ZONE THERMO");
    u8g2_DrawHLine(&s_u8g2, 0, 11, 128);

    /* 温区读数：两列三行 */
    for (int i = 0; i < n; i++) {
        int col = i % 2;
        int row = i / 2;
        snprintf(line, sizeof(line), "Z%d %5.1fC", i + 1, temps[i]);
        u8g2_DrawStr(&s_u8g2, 2 + col * 64, 21 + row * 10, line);
    }

    /* 网络状态 */
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    if (wifi_prov_is_connected()) {
        snprintf(line, sizeof(line), "IP %s", s_ip);
        u8g2_DrawStr(&s_u8g2, 2, 48, line);
        snprintf(line, sizeof(line), "MQTT %s  HTTP %s",
                 bemfa_mqtt_is_connected() ? "ON" : "--",
                 s_web_started ? "ON" : "--");
        u8g2_DrawStr(&s_u8g2, 2, 58, line);
    } else {
        u8g2_DrawStr(&s_u8g2, 2, 48, "WiFi: not connected");
        u8g2_DrawStr(&s_u8g2, 2, 58, "AP: multi-zone-thermo");
    }

    u8g2_SendBuffer(&s_u8g2);
}

/* ---------------- 联网后启动各服务 ---------------- */

static void on_wifi_state(bool connected, void *ctx)
{
    if (!connected) {
        web_server_notify_disconnected();
        return;
    }

    snprintf(s_ip, sizeof(s_ip), "%s", wifi_prov_get_ip());
    ESP_LOGI(TAG, "网络就绪，启动 MQTT");

    /* 让 Web 页面从「连接中」切到「连接成功」，3 秒后自动进主面板 */
    web_server_notify_connected();

    if (strlen(CONFIG_MZT_BEMFA_TOPIC) > 0) {
        bemfa_config_t cfg = {
            .topic = CONFIG_MZT_BEMFA_TOPIC,
            .client_id = BEMFA_CLIENT_ID,
            .broker = CONFIG_MZT_BEMFA_BROKER,
            .port = CONFIG_MZT_BEMFA_PORT,
            .data_topics = s_channel_topics,
            .data_topic_count = TEMP_SENSOR_COUNT,
        };
        bemfa_mqtt_start(&cfg);
    }
}

/* ---------------- 入口 ---------------- */

/* 诊断用的热点数组和响应缓冲区放静态区：wifi_ap_record_t 很大，
   32 条约 4KB，放在任务栈上会直接爆栈。 */
static wifi_ap_record_t s_diag_entries[32];
static char s_diag_body[1024];

/** 访问自己的 HTTP 服务取一次响应；out 非空时把响应体拷进去。返回 HTTP 状态码，失败返回 0。 */
static int http_probe(const char *url, char *out, int out_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 8000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        ESP_LOGW(TAG, "诊断: HTTP 自检 %s 初始化失败", url);
        return 0;
    }
    if (esp_http_client_open(client, 0) != ESP_OK) {
        ESP_LOGW(TAG, "诊断: HTTP 自检 %s 打开失败", url);
        esp_http_client_cleanup(client);
        return 0;
    }
    esp_http_client_fetch_headers(client);
    int code = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "诊断: HTTP 自检 %s 返回 %d", url, code);

    if (out && out_len > 0) {
        out[0] = '\0';
        int total = 0;
        while (total < out_len - 1) {
            int len = esp_http_client_read(client, out + total, out_len - 1 - total);
            if (len <= 0) {
                break;
            }
            total += len;
        }
        out[total] = '\0';
    }
    esp_http_client_cleanup(client);
    return code;
}

/* 诊断：打印当前 WiFi 工作模式，并扫描周围热点 */
static void wifi_diag(void *arg)
{
    /* 延后到 10 秒：扫描期间射频要跳信道，会打断 SoftAP 的 beacon */
    vTaskDelay(pdMS_TO_TICKS(10000));

    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    ESP_LOGI(TAG, "诊断: 当前 WiFi 模式 = %s", mode == WIFI_MODE_APSTA ? "APSTA"
                                       : mode == WIFI_MODE_AP ? "AP"
                                       : mode == WIFI_MODE_STA ? "STA" : "NONE");

    wifi_ap_record_t *entries = s_diag_entries;
    int n = wifi_prov_scan(entries, 32);
    ESP_LOGI(TAG, "诊断: 扫描到 %d 个 WiFi 热点", n);
    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "  [%d] ssid=%-24s rssi=%3d ch=%2d secure=%d",
                 i, entries[i].ssid[0] ? (char *)entries[i].ssid : "(隐藏)",
                 entries[i].rssi, entries[i].primary,
                 entries[i].authmode != WIFI_AUTH_OPEN);
    }

    /* HTTP 自检：访问自己的配网页面，验证 httpd 与路由是否正常 */
    http_probe("http://192.168.4.1/api/status", NULL, 0);

    /* DNS 劫持自检： captive.apple.com 应当被解析成 192.168.4.1 */
    ESP_LOGI(TAG, "诊断: DNS 劫持自检 %s",
             captive_dns_selftest() ? "通过（A 查询指向 192.168.4.1）" : "失败");

    /* Captive portal 自检：模拟 iOS 连上热点后的探测请求，应当拿到 302 跳转到配网页 */
    int cap_code = http_probe("http://192.168.4.1/hotspot-detect.html", NULL, 0);
    ESP_LOGI(TAG, "诊断: captive portal 探测返回 %d（期望 302）", cap_code);

    /* 扫描接口自检：第一次触发扫描（返回 scanning:true），
       等扫描跑完再取一次，应当拿到真正的列表。 */
    char *body = s_diag_body;
    http_probe("http://192.168.4.1/api/scan", body, sizeof(s_diag_body));
    ESP_LOGI(TAG, "诊断: /api/scan 第一次返回 %s", body);

    vTaskDelay(pdMS_TO_TICKS(20000));
    http_probe("http://192.168.4.1/api/scan", body, sizeof(s_diag_body));
    ESP_LOGI(TAG, "诊断: /api/scan 第二次返回 %s", body);

    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_LOGI(TAG, "启动 multi_zone_thermo");

    /* --- OLED --- */
    i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_BUS_PORT,
        .sda_io_num = PIN_NUM_SDA,
        .scl_io_num = PIN_NUM_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &s_i2c_bus));

    u8g2_Setup_ssd1306_i2c_128x64_noname_f(&s_u8g2, U8G2_R0,
                                          u8x8_byte_i2c_cb, u8x8_gpio_delay_cb);
    u8g2_InitDisplay(&s_u8g2);
    u8g2_SetPowerSave(&s_u8g2, 0);
    ESP_LOGI(TAG, "OLED 初始化完成");

    /* --- 温度传感器 --- */
    ESP_ERROR_CHECK(temp_sensors_init());

    /* --- 温控与继电器 --- */
    ESP_ERROR_CHECK(zone_ctrl_init());

    /* 巴法云下发的指令（010 温控器主题）走这里 */
    bemfa_mqtt_set_command_handler(on_bemfa_command, NULL);

    /* --- WiFi 与配网 --- */
    ESP_ERROR_CHECK(wifi_prov_start(on_wifi_state, NULL));

    /* HTTP 服务必须现在就起：配网模式下手机正是通过 192.168.4.1 打开配网页面的，
     * 那时还没连上路由器。页面内容由 root_get_handler 按连接状态自动切换。 */
    ESP_ERROR_CHECK(web_server_start());
    s_web_started = true;
    ESP_LOGI(TAG, "HTTP 服务已启动（配网模式下访问 http://192.168.4.1/）");

    xTaskCreate(wifi_diag, "wifi_diag", 6144, NULL, 3, NULL);

    /* --- 主循环：刷新屏幕 + 周期采样 + 周期上报 --- */
    uint32_t last_sample = 0;
    uint32_t last_mqtt = 0;
    float temps[TEMP_SENSOR_COUNT] = { 0 };
    int n_temps = 0;

    while (1) {
        oled_draw();

        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;

        /* 采样 + 温控判定（滞回） */
        if (now - last_sample >= SENSOR_SAMPLE_INTERVAL_MS) {
            last_sample = now;
            n_temps = temp_sensors_read(temps, TEMP_SENSOR_COUNT);
            zone_ctrl_update(temps, n_temps);
        }

        if (now - last_mqtt >= MQTT_REPORT_INTERVAL_MS) {
            last_mqtt = now;

            if (bemfa_mqtt_is_connected()) {
                /* 6 路传感器主题：#温度（004 传感器类型的数据格式） */
                for (int i = 0; i < n_temps; i++) {
                    char payload[32];
                    snprintf(payload, sizeof(payload), "#%.1f", temps[i]);
                    esp_err_t err = bemfa_mqtt_publish_to(s_channel_topics[i], payload);
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "通道 %d 上报失败: %s", i + 1, esp_err_to_name(err));
                    } else {
                        ESP_LOGI(TAG, "通道 %d (%s) 上报 %s",
                                 i + 1, s_channel_topics[i], payload);
                    }
                }
                /* 温控器主题（010）是纯下行通道：APP 设定预设温度，设备只订阅不回报。
                   往回上报会覆盖 APP 里用户刚设的值。 */
            }
        }

        vTaskDelay(pdMS_TO_TICKS(OLED_REFRESH_INTERVAL_MS));
    }
}
