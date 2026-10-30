/*
 * multi_zone_thermo —— 多路多温区温控（ESP32-WROOM-32E）
 *
 * 硬件接线：
 *   - SSD1306 OLED，I2C @ SDA=GPIO21 / SCL=GPIO22，地址 0x3C
 *   - NTC 分压接 ADC1：GPIO36 / 39 / 34 / 35 / 32 / 33，依次是温度通道 1~6
 *   - 加热继电器：GPIO13 / 14 / 27 / 17 / 18 / 19，顺序与温度通道一致，高电平触发
 *
 * 网络：
 *   - 配网：BLE（官方 protocomm）+ SoftAP 网页，两条路径并存
 *   - 远程：HTTP 服务（局域网）+ MQTT（巴法云）
 *
 * 温度采集：板子还没做好，6 路当前都走模拟值
 * （temp_sensors 里的 SENSOR_REAL_MASK 逐路开启，接好一路就把对应位置 1）。
 * 悬空通道若走真实采样，读数是噪声，会被温控误判成低温去加热，所以没接线的路一律走模拟。
 *
 * 温控判据：实测温度 < 目标温度即吸合继电器加热，≥ 目标温度一律断开（无回差）。
 * 整机只有一个目标温度，默认 25℃。
 *
 * 任务划分：app_main 只负责建资源与跑主循环，不阻塞；
 * 采样 + 温控判定 2 秒一次，巴法云上报 10 秒一次，OLED 每秒重画、每 5 秒轮播一个温区。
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
#include "sdkconfig.h"

#include "wifi_prov.h"
#include "web_server.h"
#include "bemfa_mqtt.h"
#include "bemfa_timer.h"
#include "bemfa_key.h"   /* 巴法云私钥，本地私有文件，不入 git */
#include "temp_sensors.h"
#include "zone_ctrl.h"
#include "scheduler.h"

#define TAG "mzt"

/* ---------------- OLED 参数 ---------------- */
#define I2C_BUS_PORT   0      /* 板载 I2C 控制器 0，模组只有这一个外设控制器 */
#define PIN_NUM_SDA    21     /* 模组默认 I2C 数据脚 */
#define PIN_NUM_SCL    22     /* 模组默认 I2C 时钟脚 */
#define OLED_HW_ADDR   0x3C   /* SSD1306 出厂默认地址（0x3D 是另一批模块） */
#define I2C_CLK_HZ     (400 * 1000) /* SSD1306 支持 400kHz，取满速率刷整屏更快 */
#define I2C_TIMEOUT_MS 1000   /* 单次传输超时，I2C 异常时不拖死主循环 */

/* ---------------- 业务参数 ---------------- */
#define SENSOR_SAMPLE_INTERVAL_MS 2000  /* 采样 + 温控判定，2 秒足够快且省电 */
#define MQTT_REPORT_INTERVAL_MS  10000  /* 巴法云上报，10 秒一次避免触发平台限频 */
#define OLED_REFRESH_INTERVAL_MS 1000   /* 屏幕重画周期，1 秒让轮播与数字看起来连续 */

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_oled_dev;
static u8g2_t s_u8g2;
static bool s_web_started;   /* HTTP 服务是否已起来，屏幕底行用它决定显不显示 HTTP */

/* OLED 当前显示的温区，以及轮播时定格下来的实测温度 */
static int s_disp_zone;
static float s_disp_temp;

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

/**
 * u8g2 的字节层传输回调：把 u8g2 攒好的一帧数据搬上 I2C。
 *
 * u8g2 没有 I2C 实现的细节，设备初始化、组包、发送三步都由这里代劳。
 * 帧缓冲按 u8g2 的分块协议多次 SEND 拼起来，END_TRANSFER 时才真正上总线。
 *
 * @return 0 表示失败（u8g2 会据此报错），1 表示成功
 */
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

/**
 * u8g2 的时序回调：把 u8g2 要求等待的各类延时兑现掉。
 *
 * 字节层传输与延时是两回事，u8g2 用同一套回调接口调用，这里只管等。
 *
 * @return 0 表示失败，1 表示成功
 */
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

/* 「云端已知的整机状态」：与 zone_ctrl 里的实际状态不一致时补发一次。
   单独记一份而不是每次都上报，是为了避免收到 APP 指令后又把同一个值回传回去，
   形成「下发 → 上报 → 云端再下发」的回声。 */
static int   s_cloud_mode;
static float s_cloud_target;
static bool  s_cloud_power;
static bool  s_cloud_valid;

/* 定时同步任务是否已启动（等巴法云连上再起） */
static bool  s_timer_sync_started;

/**
 * 把整机状态（开关 / 模式 / 目标温度）同步到巴法云 010 温控器主题。
 *
 * 报文用的是 APP 自己下发的那一套「on#模式#温度」/「off」——
 * 这是巴法云解析器本来就认识的格式，开关、模式、目标温度三项一次带全。
 * （早先试过的 t1=设定温度 会把云端保存的数据整体覆盖掉，缺了开关和模式，
 *   APP 上的温控器就显示成「关闭」了。）
 *
 * @return true 表示云端已经是最新状态（无需再发或已发成功）
 */
static bool sync_state_to_cloud(void)
{
    int mode = zone_ctrl_get_mode();
    float target = zone_ctrl_get_target();
    bool power = zone_ctrl_get_power();

    if (s_cloud_valid &&
        mode == s_cloud_mode && target == s_cloud_target && power == s_cloud_power) {
        return true;
    }
    if (!bemfa_mqtt_is_connected()) {
        /* 没连上就不记，云端保持旧值；等连上后下一轮会自动补发 */
        return false;
    }

    /* 关机也带上模式与目标温度：巴法云是整条数据覆盖存的，
       只发 off 会把云端里的设定温度一起抹掉，APP 上就变成 0。
       格式与开机对称（off#模式#温度），云端解析器认得。 */
    char payload[32];
    snprintf(payload, sizeof(payload), "%s#%d#%.0f", power ? "on" : "off", mode, target);

    if (bemfa_mqtt_publish_to(CONFIG_MZT_BEMFA_TOPIC, payload) != ESP_OK) {
        return false;
    }

    s_cloud_mode = mode;
    s_cloud_target = target;
    s_cloud_power = power;
    s_cloud_valid = true;
    ESP_LOGI(TAG, "整机状态已同步到巴法云: %s", payload);
    return true;
}

/**
 * 解析巴法云 010 温控器主题下发的报文。
 * 协议（实测抓包，与空调 005 同构）：on#模式#温度 / off
 *   模式：0 自动 2 制冷 3 制热 4 通风 5 节能
 *   温度：绝对值，APP 的 ± 按钮改的就是它
 */
static void on_bemfa_command(const char *topic, const char *payload, void *ctx)
{
    /* 打印原文：APP 的报文格式（比如关机到底发 off 还是 off#模式#温度）
       只有看到原文才能确定，猜错一次就得重新烧一遍 */
    ESP_LOGI(TAG, "巴法云下发: [%s]", payload);

    if (strcmp(payload, "off") == 0) {
        zone_ctrl_set_power(false);
        /* 不能记成「云端已知」：光秃秃的 off 会把云端存的那条数据整条覆盖掉，
           设定温度跟着变成 0（APP 上就显示目标 0℃）。
           置无效，让主循环下一轮回传 off#模式#温度 把它补回来。 */
        s_cloud_valid = false;
        ESP_LOGI(TAG, "巴法云下发: 全部停止加热");
        return;
    }

    /* 云端定时到点下发的就是纯 "on"（2 字节，不带模式与温度）：
       按当前设定开机即可，别当成无法识别的报文丢掉 ——
       丢掉的话 APP 里的「打开设备」定时到点后设备根本不会开机。 */
    if (strcmp(payload, "on") == 0) {
        zone_ctrl_set_power(true);
        /* 同 off：光秃秃的 on 会把云端存的设定温度抹成 0，必须回传一条完整的。
           置无效，让主循环下一轮补发 on#模式#温度。 */
        s_cloud_valid = false;
        ESP_LOGI(TAG, "巴法云下发: 开（云端定时触发），模式 %d，目标 %.0f℃",
                 zone_ctrl_get_mode(), zone_ctrl_get_target());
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
        float max = zone_ctrl_get_max_target();
        /* set_target 内部会截到上限：APP 拖到 100，设备也只按上限加热 */
        zone_ctrl_set_target(target);

        if (target > max) {
            ESP_LOGW(TAG, "巴法云下发 %.0f℃ 超过上限 %.0f℃，按上限执行并回写", target, max);
            /* 记 APP 发来的原值（不是截断后的值）：下一轮同步会发现两边不一致，
               主动发一条上限值，把 APP 上的显示纠正过来 */
            s_cloud_target = target;
        } else {
            /* 云端刚下发的状态它自己当然知道，记下来就别再回传同一个值 */
            s_cloud_target = zone_ctrl_get_target();
        }
        s_cloud_mode = zone_ctrl_get_mode();
        s_cloud_power = zone_ctrl_get_power();
        s_cloud_valid = true;
        ESP_LOGI(TAG, "巴法云下发: 开，模式 %d，目标 %.0f℃（上限 %.0f℃）",
                 mode, zone_ctrl_get_target(), max);
    } else {
        ESP_LOGI(TAG, "巴法云下发: 开，模式 %d，目标温度未设定（保留原值）", mode);
        /* 温度为 0 说明 APP 那边也没有设定值（多半是之前关机时被清空了）。
           强制补发一次当前状态，把 APP 上的显示纠正回来。 */
        s_cloud_valid = false;
    }
}

/**
 * 外网是否可用：巴法云连上了就说明 DNS 与路由都通了。
 *
 * 定时同步只在这种时候才发 HTTP 请求 ——
 * 连接中途失败会踩 lwIP 的 select 信号量坑（esp-idf issue #242 / #14957）。
 *
 * @return true 外网可用
 */
static bool cloud_online(void)
{
    return bemfa_mqtt_is_connected();
}

/* ---------------- OLED 绘制 ---------------- */

/* 每 5 秒轮播到下一个温区 */
#define OLED_ZONE_ROTATE_MS 5000

/* 版面：128x64 分 5 行 3 列
 *   行1  (y  0..12)  列1 = WiFi 名        列2+3 = IP 地址
 *   行2-4(y 13..50)  列1 = 预设温度      列2+3 = 实际温度（大字）
 *   行5  (y 51..63)  列1 = MQTT，列1/2 = HTTP，列2+3 = 六路加热指示
 */
#define OLED_ROW1_BOTTOM   12   /* 行1 下沿 */
#define OLED_ROW5_TOP      51   /* 行5 上沿 */
#define OLED_COL1_END      43   /* 左边三分之一 = x 0..42 */
#define OLED_COL2_END      21   /* 行5 里 MQTT 与 HTTP 的分界 */
#define OLED_LABEL_Y       24   /* 中间区的小字基线（区域3 SET） */
#define OLED_LABEL4_Y      25   /* 中间区的小字基线（区域4 Z1） */
#define OLED_VALUE_Y       47   /* 中间区大字的基线 */
#define OLED_ROW1_TEXT_Y   9    /* 行1 文字基线（5x7） */
#define OLED_ROW1_IP_Y     11   /* 行1 文字基线（6x10） */
#define OLED_ROW5_TEXT_Y   59   /* 行5 文字基线 */

/* 区域 3 预设温度：数字号字体，从大到小挑放得下的 */
static const uint8_t *const s_temp_fonts[] = {
    u8g2_font_10x20_tf,
    u8g2_font_9x18_tf,
    u8g2_font_7x14_tf,
};

/* 区域 4 实际温度：按高度命名的字体族，比 10x20（字高 13px）大一档 */
static const uint8_t *const s_big_fonts[] = {
    u8g2_font_lubR24_tf,
    u8g2_font_logisoso22_tf,
    u8g2_font_ncenB18_tf,
    u8g2_font_10x20_tf,
};

/** 度符号圆圈的半径：跟着数字字高走 */
static int unit_radius(int ascent)
{
    return (ascent >= 20) ? 4 : 3;
}

/**
 * 画温度单位「°C」。u8g2 内置字体没有 ° 字形，用一个小圆圈代替。
 * 调用前字体应是温度数字用的字体（靠 ascent 定圆的大小与高度），函数内部切到 unit_font 画 C。
 */
static void draw_unit_c(u8g2_t *g, int x, int y, const uint8_t *unit_font)
{
    int ascent = u8g2_GetFontAscent(g);
    int r = unit_radius(ascent);
    int deg_y = y - ascent + r + 1;          /* 圆心对齐数字顶部 */
    u8g2_DrawCircle(g, x + r, deg_y, r, U8G2_DRAW_ALL);
    u8g2_SetFont(g, unit_font);
    u8g2_DrawStr(g, x + 2 * r + 3, y, "C");
}

/**
 * 在给定宽度的格子里画温度数值 + 单位「°C」；
 * fonts 里挑第一个「数字 + 单位」放得下的字号。
 * @param right_align true = 靠右对齐（右下角），false = 居中
 */
static void draw_temp_value(u8g2_t *g, int x0, int cell_w, int y, const char *num,
                            const uint8_t *const *fonts, int font_count,
                            const uint8_t *unit_font, bool right_align)
{
    for (int i = 0; i < font_count; i++) {
        u8g2_SetFont(g, fonts[i]);
        int nw = u8g2_GetStrWidth(g, num);

        /* 量单位宽度：圆圈直径 + 间隙 + C 的宽度 */
        u8g2_SetFont(g, unit_font);
        int cw = u8g2_GetStrWidth(g, "C");
        u8g2_SetFont(g, fonts[i]);
        int r = unit_radius(u8g2_GetFontAscent(g));
        int unit_w = 2 * r + 3 + cw;

        if (nw + unit_w > cell_w) {
            continue;
        }
        int x = right_align ? (x0 + cell_w - nw - unit_w)
                            : (x0 + (cell_w - nw - unit_w) / 2);
        u8g2_DrawStr(g, x, y, num);
        draw_unit_c(g, x + nw + 2, y, unit_font);
        return;
    }

    /* 都放不下：最小的字号靠左显示，允许压到格线外 */
    u8g2_SetFont(g, fonts[font_count - 1]);
    u8g2_DrawStr(g, x0, y, num);
    draw_unit_c(g, x0 + u8g2_GetStrWidth(g, num) + 2, y, unit_font);
}

/**
 * 在 max_px 宽度内显示 text：放不下就按「前 max_letters 个字母 + ...」截断，
 * 仍放不下则继续缩短前缀。调用前要先设好字体。
 */
static void draw_text_fit(u8g2_t *g, int x, int y, int max_px, const char *text, int max_letters)
{
    char buf[40];

    if (u8g2_GetStrWidth(g, text) <= max_px) {
        u8g2_DrawStr(g, x, y, text);
        return;
    }

    int len = (int)strlen(text);
    if (len > max_letters) {
        len = max_letters;
    }
    while (len > 0) {
        memcpy(buf, text, len);
        buf[len] = '\0';
        strncat(buf, "...", sizeof(buf) - strlen(buf) - 1);
        if (u8g2_GetStrWidth(g, buf) <= max_px) {
            u8g2_DrawStr(g, x, y, buf);
            return;
        }
        len--;
    }
    u8g2_DrawStr(g, x, y, "...");
}

/**
 * 从 from 之后找下一个启用的温室（轮播用），只在启用的路里绕圈。
 *
 * @param from 当前显示的温室序号，-1 表示还没有（一路都没启用时也是它）
 * @return 下一个启用的序号；一路都没启用返回 -1
 */
static int next_enabled_zone(int from)
{
    for (int k = 1; k <= ZONE_CTRL_COUNT; k++) {
        int i = (from + k) % ZONE_CTRL_COUNT;
        if (zone_ctrl_is_enabled(i)) {
            return i;
        }
    }
    return -1;
}

/**
 * 重画整屏 OLED。
 *
 * 画面取自 zone_ctrl：当前显示的温区、该路实测温度与加热状态。
 * 屏幕是 128x64 分 5 行 3 列的网格，版面坐标见上面的 OLED_ROW 与 OLED_COL 系列常量。
 */
static void oled_draw(void)
{
    char line[40];

    /* 当前显示的温区与定格下来的实测温度（由主循环每 5 秒切换一次） */
    int idx = s_disp_zone;
    const zone_ctrl_state_t *z = zone_ctrl_get(idx);

    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetFontMode(&s_u8g2, 0);

    /* ---- 表格线 ---- */
    u8g2_DrawFrame(&s_u8g2, 0, 0, 128, 64);
    u8g2_DrawHLine(&s_u8g2, 0, OLED_ROW1_BOTTOM, 128);
    u8g2_DrawHLine(&s_u8g2, 0, OLED_ROW5_TOP, 128);
    u8g2_DrawVLine(&s_u8g2, OLED_COL1_END, 0, 64);
    u8g2_DrawVLine(&s_u8g2, OLED_COL2_END, OLED_ROW5_TOP, 13);

    /* ---- 区域 1：WiFi 名 ---- */
    char ssid[33] = "";
    bool prov = wifi_prov_is_provisioning();
    if (wifi_prov_is_connected()) {
        wifi_config_t cfg;
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
            snprintf(ssid, sizeof(ssid), "%s", (char *)cfg.sta.ssid);
        }
    }
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    draw_text_fit(&s_u8g2, 1, OLED_ROW1_TEXT_Y, OLED_COL1_END - 2,
                  ssid[0] ? ssid : (prov ? "AP" : "---"), 6);

    /* ---- 区域 2：IP 地址 ---- */
    char ip[16];
    if (wifi_prov_is_connected()) {
        snprintf(ip, sizeof(ip), "%s", wifi_prov_get_ip());
    } else if (prov) {
        /* 配网模式下本机可访问地址是 SoftAP 的地址 */
        snprintf(ip, sizeof(ip), "%s", "192.168.4.1");
    } else {
        /* 断网重连中，SoftAP 还没开，没有可访问地址 */
        snprintf(ip, sizeof(ip), "%s", "0.0.0.0");
    }
    u8g2_SetFont(&s_u8g2, u8g2_font_6x10_tf);
    int w = u8g2_GetStrWidth(&s_u8g2, ip);
    int ip_y = OLED_ROW1_IP_Y;
    if (w > 127 - OLED_COL1_END - 2) {
        /* IP 太长放不下，退回小字 */
        u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
        w = u8g2_GetStrWidth(&s_u8g2, ip);
        ip_y = OLED_ROW1_TEXT_Y;
    }
    u8g2_DrawStr(&s_u8g2, OLED_COL1_END + 1 + (127 - OLED_COL1_END - w) / 2, ip_y, ip);

    /* ---- 区域 3：预设温度 ---- */
    u8g2_SetFont(&s_u8g2, u8g2_font_6x10_tf);
    u8g2_DrawStr(&s_u8g2, 3, OLED_LABEL_Y, "SET");

    snprintf(line, sizeof(line), "%.0f", zone_ctrl_get_target());
    draw_temp_value(&s_u8g2, 1, OLED_COL1_END - 2, OLED_VALUE_Y, line,
                    s_temp_fonts, (int)(sizeof(s_temp_fonts) / sizeof(s_temp_fonts[0])),
                    u8g2_font_6x10_tf, false);

    /* ---- 区域 4：实际温度（大字，靠右下角）+ 温区号 + 加热指示 ---- */
    u8g2_SetFont(&s_u8g2, u8g2_font_ncenB10_tf);
    if (idx >= 0) {
        snprintf(line, sizeof(line), "Z%d", idx + 1);
        u8g2_DrawStr(&s_u8g2, OLED_COL1_END + 3, OLED_LABEL4_Y, line);
        if (z && z->heating) {
            u8g2_DrawDisc(&s_u8g2, OLED_COL1_END + 27, OLED_LABEL4_Y - 7, 3, U8G2_DRAW_ALL);
        }
    } else {
        /* 一路温室都没启用：没有温区可显示，温度位留 -- */
        u8g2_DrawStr(&s_u8g2, OLED_COL1_END + 3, OLED_LABEL4_Y, "--");
    }

    /* 定格值：这 5 秒内不随实时采样变化，方便用户看清 */
    if (idx < 0 || s_disp_temp < ZONE_TEMP_INVALID) {
        snprintf(line, sizeof(line), "--");     /* 读数无效，不显示温度 */
    } else {
        snprintf(line, sizeof(line), "%.0f", s_disp_temp);
    }
    draw_temp_value(&s_u8g2, OLED_COL1_END + 1, 127 - OLED_COL1_END - 2, OLED_VALUE_Y, line,
                    s_big_fonts, (int)(sizeof(s_big_fonts) / sizeof(s_big_fonts[0])),
                    u8g2_font_ncenB14_tf, true);

    /* ---- 区域 5 / 6：MQTT / HTTP（没就绪就留空） ---- */
    u8g2_SetFont(&s_u8g2, u8g2_font_4x6_tf);
    if (bemfa_mqtt_is_connected()) {
        w = u8g2_GetStrWidth(&s_u8g2, "MQTT");
        u8g2_DrawStr(&s_u8g2, 1 + (OLED_COL2_END - w) / 2, OLED_ROW5_TEXT_Y, "MQTT");
    }
    if (s_web_started) {
        w = u8g2_GetStrWidth(&s_u8g2, "HTTP");
        u8g2_DrawStr(&s_u8g2, OLED_COL2_END + 1 + (OLED_COL1_END - OLED_COL2_END - w) / 2,
                     OLED_ROW5_TEXT_Y, "HTTP");
    }

    /* ---- 区域 7：各路加热状态，黑底反白 = 正在加热 ----
       只画启用的温室，位置仍按原编号固定，编号和接线不会错位 */
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        if (!zone_ctrl_is_enabled(i)) {
            continue;
        }
        const zone_ctrl_state_t *zi = zone_ctrl_get(i);
        int bx = OLED_COL1_END + 2 + i * 14;
        u8g2_DrawBox(&s_u8g2, bx, 53, 11, 9);
        line[0] = (char)('1' + i);
        line[1] = '\0';
        if (zi && zi->heating) {
            u8g2_SetFontMode(&s_u8g2, 1);
        }
        u8g2_DrawStr(&s_u8g2, bx + 3, OLED_ROW5_TEXT_Y, line);
        u8g2_SetFontMode(&s_u8g2, 0);
    }

    u8g2_SendBuffer(&s_u8g2);
}

/* ---------------- 联网后启动各服务 ---------------- */

/**
 * WiFi 连接状态回调：掉线时让网页退回配网页，连上时启动巴法云 MQTT。
 *
 * @param connected true 表示已拿到 IP
 */
static void on_wifi_state(bool connected, void *ctx)
{
    if (!connected) {
        web_server_notify_disconnected();
        return;
    }

    ESP_LOGI(TAG, "网络就绪，启动 MQTT");

    /* 联网后才有网络时间：定时任务靠它判断到点（北京时间） */
    scheduler_time_start();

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

/**
 * 程序入口：初始化各硬件与服务，然后在主循环里跑周期任务。
 *
 * 初始化顺序有讲究：OLED → 温度传感器 → 温控/继电器 → WiFi → HTTP 服务。
 * HTTP 必须最后起且不能等 WiFi：配网模式下手机正是靠 192.168.4.1 打开配网页面的，
 * 那时还连不上路由器。
 */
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

    /* --- 定时任务（时间来源是联网后的 SNTP 对时） --- */
    ESP_ERROR_CHECK(scheduler_init());

    /* 巴法云下发的指令（010 温控器主题）走这里 */
    bemfa_mqtt_set_command_handler(on_bemfa_command, NULL);

    /* 巴法云定时同步：web 端与 APP 端的定时表要一致。
       私钥只在这里注入一次，组件内部不接触凭据。
       同步任务要等网络起来才能启动 —— lwIP 没初始化时发 HTTP 会直接断言重启；
       「外网可用」的判断借巴法云的连接状态：连上了才说明 DNS 与路由都通了。 */
    if (strlen(CONFIG_MZT_BEMFA_TOPIC) > 0) {
        bemfa_timer_set_credentials(BEMFA_CLIENT_ID, CONFIG_MZT_BEMFA_TOPIC);
        bemfa_timer_set_online_check(cloud_online);
    }

    /* --- WiFi 与配网 --- */
    ESP_ERROR_CHECK(wifi_prov_start(on_wifi_state, NULL));

    /* HTTP 服务必须现在就起：配网模式下手机正是通过 192.168.4.1 打开配网页面的，
     * 那时还没连上路由器。页面内容由 root_get_handler 按连接状态自动切换。 */
    ESP_ERROR_CHECK(web_server_start());
    s_web_started = true;
    ESP_LOGI(TAG, "HTTP 服务已启动（配网模式下访问 http://192.168.4.1/）");

    /* --- 主循环：刷新屏幕 + 周期采样 + 温区轮播 + 周期上报 --- */
    uint32_t last_sample = 0;
    uint32_t last_mqtt = 0;
    uint32_t last_zone = xTaskGetTickCount() * portTICK_PERIOD_MS;
    float temps[TEMP_SENSOR_COUNT] = { 0 };
    int n_temps = 0;

    /* 先采一次，屏幕一开机就有温度可显示 */
    n_temps = temp_sensors_read(temps, TEMP_SENSOR_COUNT);
    zone_ctrl_update(temps, n_temps);
    s_disp_zone = next_enabled_zone(-1);
    s_disp_temp = (s_disp_zone >= 0) ? zone_ctrl_get(s_disp_zone)->current : ZONE_TEMP_INVALID;
    last_sample = xTaskGetTickCount() * portTICK_PERIOD_MS;

    while (1) {
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;

        /* 采样 + 温控判定（无回差：低于目标就加热） */
        if (now - last_sample >= SENSOR_SAMPLE_INTERVAL_MS) {
            last_sample = now;
            n_temps = temp_sensors_read(temps, TEMP_SENSOR_COUNT);
            zone_ctrl_update(temps, n_temps);
        }

        /* 温区轮播：每 5 秒切到下一个「启用」的温室，并把该路的实测温度定格下来，
         * 接下来的 5 秒里屏幕显示这个定值不再变动，方便用户看清数字。
         * 在设置里取消勾选当前这一路时，这里下一轮自然会跳到别的启用路。 */
        if (now - last_zone >= OLED_ZONE_ROTATE_MS) {
            last_zone = now;
            s_disp_zone = next_enabled_zone(s_disp_zone);
            const zone_ctrl_state_t *zz = zone_ctrl_get(s_disp_zone);
            s_disp_temp = zz ? zz->current : ZONE_TEMP_INVALID;
            if (s_disp_zone >= 0) {
                ESP_LOGI(TAG, "屏幕轮播到温区 %d，定格温度 %.1f℃", s_disp_zone + 1, s_disp_temp);
            }
        }

        oled_draw();

        /* 整机状态回传巴法云：网页改了目标温度/开关/模式后，1 秒内把新状态推给云端，
           APP 里的显示跟着变；反之 APP 改的值网页本来就直接读 zone_ctrl，
           显示自然同步。状态没变时这里不做任何网络动作。 */
        sync_state_to_cloud();

        /* 定时同步任务等巴法云连上再起：那时 DNS 与外网都确认可用，
           发 HTTPS 请求不会踩连接中途失败的坑 */
        if (!s_timer_sync_started && cloud_online()) {
            s_timer_sync_started = true;
            bemfa_timer_start();
        }

        if (now - last_mqtt >= MQTT_REPORT_INTERVAL_MS) {
            last_mqtt = now;

            if (bemfa_mqtt_is_connected()) {
                /* 6 路传感器主题：#温度（004 传感器类型的数据格式）。
                   未启用的温室不上报：云端那条主题会停在最后一次的数值，
                   巴法云 004 格式没有「无效」语义，没法清空。 */
                for (int i = 0; i < n_temps; i++) {
                    if (!zone_ctrl_is_enabled(i)) {
                        continue;
                    }
                    if (temps[i] < ZONE_TEMP_INVALID) {
                        continue;   /* 读数无效，不往云端发 -99 */
                    }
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
                /* 温控器主题（010）：整机状态的回传放在下面的主循环里做，
                   不用等这 10 秒的上报周期。 */
            }
        }

        vTaskDelay(pdMS_TO_TICKS(OLED_REFRESH_INTERVAL_MS));
    }
}
