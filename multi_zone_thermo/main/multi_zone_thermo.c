/*
 * multi_zone_thermo —— 多路多温区温控（ESP32-WROOM-32E）
 *
 * 硬件接线：
 *   - SSD1306 OLED，I2C @ SDA=GPIO21 / SCL=GPIO22，地址 0x3C
 *   - SHT4x 温湿度，I2C1 @ SDA=GPIO4 / SCL=GPIO5，地址 0x44
 *   - NTC 分压接 ADC1：GPIO36 / 39 / 34 / 35 / 32 / 33，依次是温度通道 1~6
 *   - 加热继电器：GPIO13 / 14 / 27 / 17 / 18 / 19，顺序与温度通道一致，高电平触发
 *
 * 网络：
 *   - 配网：SoftAP 网页（连热点 multi-zone-thermo 后浏览器开 10.10.10.10）；蓝牙已关闭
 *   - 远程：HTTP 服务（局域网）+ MQTT（阿里云）
 *
 * 温度采集：6 路 NTC 全部接好，默认走真实采样
 * （temp_sensors 里的 SENSOR_REAL_MASK 逐路开启，某路临时断开就把对应位清 0，
 *   该路改走模拟值，避免悬空噪声被温控误判成低温去加热）。
 *
 * 温控判据：实测温度 < 目标温度即吸合继电器加热，≥ 目标温度一律断开（无回差）。
 * 整机只有一个目标温度，默认 25℃。
 *
 * 任务划分：app_main 只负责建资源与跑主循环，不阻塞；
 * 采样 + 温控判定 2 秒一次，阿里云上报 5 秒一次，OLED 每秒重画、每 5 秒轮播一个温区。
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_task_wdt.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "u8g2.h"
#include "sdkconfig.h"

#include "wifi_prov.h"
#include "device_id.h"
#include "web_server.h"
#include "aliyun_mqtt.h"
#include "aliyun_thing.h"
#include "aliyun_key.h"   /* 编译期三元组（不入 git），NVS 没有时用它灌一次 */
#include "temp_sensors.h"
#include "sht4x.h"
#include "zone_ctrl.h"
#include "scheduler.h"
#include "llm.h"
#include "agent.h"
#include "taskmgr.h"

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
#define MQTT_REPORT_INTERVAL_MS  5000   /* 阿里云上报，5 秒一次；云端对单设备上报有频率限制 */
#define OLED_REFRESH_INTERVAL_MS 1000   /* 屏幕重画周期，1 秒让轮播与数字看起来连续 */

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_oled_dev;
static u8g2_t s_u8g2;
static bool s_web_started;   /* HTTP 服务是否已起来，屏幕底行用它决定显不显示 HTTP */

/* 阿里云接入是否已启动（等 SNTP 对上时间后才启动，见主循环） */
static bool s_aliyun_started;

/* OLED 当前显示的温区，以及轮播时定格下来的实测温度 */
static int s_disp_zone;
static float s_disp_temp;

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
#define OLED_ID_X          74   /* 设备编号可用区左沿：加热圆点右侧（x 67..73）之后 */
#define OLED_ID_Y          21   /* 设备编号基线：行1 横线(y=12) 与实测温度大字顶沿(y≈23) 之间 */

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
    /* 本地模式与断网备用热点都只有热点可用，但含义完全不同：
       前者是用户主动选的持久状态，后者是路由器掉了的临时回退。 */
    draw_text_fit(&s_u8g2, 1, OLED_ROW1_TEXT_Y, OLED_COL1_END - 2,
                  ssid[0] ? ssid
                          : (wifi_prov_is_local_mode() ? "LOCAL"
                                                       : (prov ? "AP" : "---")), 6);

    /* ---- 区域 2：IP 地址 ---- */
    /* wifi_prov_get_ip() 已经把三种情况分清了：联网时是 STA 地址；
       热点开着（配网 / 备用热点 / 本地模式）时是 SoftAP 地址；
       都没开时返回 0.0.0.0 —— 那时确实没有任何可访问地址。
       0.0.0.0 显示在屏幕上像设备死机，换成 "--"。 */
    char ip[16];
    const char *addr = wifi_prov_get_ip();
    snprintf(ip, sizeof(ip), "%s", strcmp(addr, "0.0.0.0") == 0 ? "--" : addr);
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

    /* ---- 设备编号：区域 4 右上角那条空带（加热圆点右侧、实测温度大字上方）----
       未烧录编号时显示 "--"，产线漏写能当场看出来，而不是靠猜。 */
    snprintf(line, sizeof(line), "#%s", device_id_is_set() ? device_id_get() : "--");
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    int id_w = u8g2_GetStrWidth(&s_u8g2, line);
    if (id_w > 127 - OLED_ID_X) {
        /* 8 位编号配 5x7 字体刚好超出一格，退到 4x6 */
        u8g2_SetFont(&s_u8g2, u8g2_font_4x6_tf);
        id_w = u8g2_GetStrWidth(&s_u8g2, line);
    }
    u8g2_DrawStr(&s_u8g2, 127 - id_w, OLED_ID_Y, line);

    /* ---- 区域 5 / 6：MQTT / HTTP（没就绪就留空） ---- */
    u8g2_SetFont(&s_u8g2, u8g2_font_4x6_tf);
    if (aliyun_mqtt_is_connected()) {
        w = u8g2_GetStrWidth(&s_u8g2, "MQTT");
        u8g2_DrawStr(&s_u8g2, 1 + (OLED_COL2_END - w) / 2, OLED_ROW5_TEXT_Y, "MQTT");
    }
    if (s_web_started) {
        w = u8g2_GetStrWidth(&s_u8g2, "HTTP");
        u8g2_DrawStr(&s_u8g2, OLED_COL2_END + 1 + (OLED_COL1_END - OLED_COL2_END - w) / 2,
                     OLED_ROW5_TEXT_Y, "HTTP");
    }

    /* ---- 区域 7：各路加热状态 ----
       四种样子，靠方块的填充与否区分：
         实心方块 + 暗色路号   正在加热
         空心方框 + 亮色路号   正常工作，当前没在加热
         X                    不正常工作（传感器没读数，也不会拿它判断加热）
         空                    这路没开启
       位置按原编号固定，编号和接线不会错位 */
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        if (!zone_ctrl_is_enabled(i)) {
            continue;               /* 没开启：这格空着 */
        }
        const zone_ctrl_state_t *zi = zone_ctrl_get(i);
        int bx = OLED_COL1_END + 2 + i * 14;

        line[0] = (char)('1' + i);
        line[1] = '\0';

        if (zi == NULL || zi->current < ZONE_TEMP_INVALID) {
            /* 不正常工作：屏幕上就一个 X */
            u8g2_DrawStr(&s_u8g2, bx + 2, OLED_ROW5_TEXT_Y, "X");
        } else if (zi->heating) {
            /* 正在加热：实心正方形，路号用反白（暗色）画在块上 */
            for (int yy = 53; yy <= 61; yy++) {
                u8g2_DrawHLine(&s_u8g2, bx, yy, 9);
            }
            u8g2_SetFontMode(&s_u8g2, 1);
            u8g2_DrawStr(&s_u8g2, bx + 2, OLED_ROW5_TEXT_Y, line);
            u8g2_SetFontMode(&s_u8g2, 0);
        } else {
            /* 正常工作但当前没加热：空心正方形 */
            u8g2_DrawBox(&s_u8g2, bx, 53, 9, 9);
            u8g2_DrawStr(&s_u8g2, bx + 2, OLED_ROW5_TEXT_Y, line);
        }
    }

    u8g2_SendBuffer(&s_u8g2);
}

/* ---------------- 联网后启动各服务 ---------------- */

/**
 * WiFi 连接状态回调：掉线时让网页退回配网页，连上时启动阿里云 MQTT。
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
}

/* ---------------- 入口 ---------------- */

/* ---------------- 内存观测 ----------------
 *
 * 这台设备没有 PSRAM，堆是硬约束：模型功能要再开一条 TLS 连接，
 * 握手要的是一整块**连续**内存，堆再大但碎成一地也握不上手。
 * 所以每加一个吃内存的功能，都在启动完成时打一行基线。
 */
static void mem_report(const char *tag)
{
    ESP_LOGI(TAG, "[内存 %s] 堆 %u / 最大连续块 %u / 历史最小堆 %u",
             tag,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)esp_get_minimum_free_heap_size());
}

/* ---------------- 任务系统 ---------------- */

/**
 * @brief 任务系统用的墙钟时间源。
 *
 * 返回 -1 表示「还不知道现在几点」—— 还没联网校过时。
 * 定时任务建不了（算不出到期时刻就别硬建），条件任务不受影响。
 */
static int64_t mzt_task_now(void)
{
    if (!scheduler_time_valid()) {
        return -1;
    }
    return (int64_t)time(NULL);
}

/** 任务执行完的通知 → 冒到会话里。 */
static void mzt_task_notify(const char *text, void *ctx)
{
    (void)ctx;
    agent_notify(text);
}

/**
 * 程序入口：初始化各硬件与服务，然后在主循环里跑周期任务。
 *
 * 初始化顺序有讲究：OLED → 温度传感器 → 温控/继电器 → WiFi → HTTP 服务。
 * HTTP 必须最后起且不能等 WiFi：配网模式下手机正是靠热点地址打开配网页面的，
 * 那时还连不上路由器。
 */
void app_main(void)
{
    ESP_LOGI(TAG, "启动 multi_zone_thermo");

    /* 网页 OTA 开了回滚保护：新固件必须自己确认「我起来了」，否则 bootloader
       下次启动会退回上一个固件。放在最前面 —— 能跑到这里就说明新固件能启动，
       后面某个外设初始化失败不该让它被反复回滚。 */
    esp_ota_mark_app_valid_cancel_rollback();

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

    /* --- 环境温湿度（SHT4x，接在 I2C1 上） ---
       传感器没接时不算错误：组件内部会一直重试，网页显示「--」即可。
       所以这里不能用 ESP_ERROR_CHECK —— 那会让整机陷入重启循环。 */
    esp_err_t sht_err = sht4x_init();
    if (sht_err != ESP_OK) {
        ESP_LOGW(TAG, "SHT4x 初始化失败（%s），环境温湿度显示不可用",
                 esp_err_to_name(sht_err));
    }

    /* --- 温控与继电器 --- */
    ESP_ERROR_CHECK(zone_ctrl_init());

    /* --- 定时任务（时间来源是联网后的 SNTP 对时） --- */
    ESP_ERROR_CHECK(scheduler_init());

    /* 物模型映射：把云端下发的属性写回 zone_ctrl / scheduler，
       并把设备状态打包成 ALINK JSON 上报 */
    ESP_ERROR_CHECK(aliyun_thing_init());

    /* --- WiFi 与配网 --- */
    /* 设备编号必须在开热点之前读出来：热点名带编号后缀 */
    ESP_ERROR_CHECK(device_id_init());
    ESP_ERROR_CHECK(wifi_prov_start(on_wifi_state, NULL));

    /* HTTP 服务必须现在就起：配网模式下手机正是通过热点地址打开配网页面的，
     * 那时还没连上路由器。页面内容由 root_get_handler 按连接状态自动切换。 */
    ESP_ERROR_CHECK(web_server_start());
    s_web_started = true;
    ESP_LOGI(TAG, "HTTP 服务已启动（配网模式下访问 http://%s/）", WIFI_PROV_AP_IP);

    /* --- 模型客户端与会话：只做本地准备（读 NVS、装信任锚、建任务），不联网 --- */
    ESP_ERROR_CHECK(llm_init());
    ESP_ERROR_CHECK(agent_init());

    /* --- 任务系统：读 NVS 恢复任务表，起每秒一次的调度任务 --- */
    task_set_now_cb(mzt_task_now);
    task_set_notify_cb(mzt_task_notify, NULL);
    ESP_ERROR_CHECK(task_init());

    mem_report("启动完成");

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

    /* 主循环任务登记进任务看门狗，并在每轮开头喂狗。
       不登记的话只有空闲任务被监控：主循环若卡在某个阻塞调用上（I2C 超时、
       驱动等信号量），CPU 其实是空的，空闲任务照常运行，看门狗永远不会触发。 */
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    while (1) {
        esp_task_wdt_reset();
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

        /* 本地模式：不连路由器，云端自然连不上，主动把它停掉省得一直重连。
           退出本地模式后 s_aliyun_started 复位，重新联网时这一段会自动再启动。 */
        if (wifi_prov_is_local_mode()) {
            if (s_aliyun_started) {
                s_aliyun_started = false;
                aliyun_mqtt_stop();
                ESP_LOGI(TAG, "本地模式：已停止云端连接");
            }
        }

        /* 云端接入等本次开机 SNTP 对上时间再启动：签名里的时间戳取的是系统时间，
           掉电后首次上电时是 1970 年，阿里云会判定设备时间异常直接拒连接。
           这里用严格判据 scheduler_time_synced() 而不是 scheduler_time_valid()：
           网络恢复瞬间，若拿 RTC 里漂移过的时间抢先连上去，同样会被云端拒绝。
           三元组的来源：NVS（web 设置页录入）优先；
           NVS 没有时回退到编译期常量（main/aliyun_key.h，不入 git），
           并把这份编译期值灌进 NVS，之后 web 改了就覆盖 NVS。 */
        if (!s_aliyun_started && !wifi_prov_is_local_mode() && scheduler_time_synced()) {
            s_aliyun_started = true;

            aliyun_credentials_t cred;
            if (aliyun_credentials_load(&cred) != ESP_OK) {
                /* NVS 没有有效三元组，用编译期常量灌一次 */
                memset(&cred, 0, sizeof(cred));
                snprintf(cred.product_key, sizeof(cred.product_key), "%s", ALIYUN_PRODUCT_KEY);
                snprintf(cred.device_name, sizeof(cred.device_name), "%s", ALIYUN_DEVICE_NAME);
                snprintf(cred.device_secret, sizeof(cred.device_secret), "%s", ALIYUN_DEVICE_SECRET);
                if (aliyun_credentials_valid(&cred)) {
                    aliyun_credentials_save(&cred);
                    ESP_LOGI(TAG, "已把编译期三元组写入 NVS：%s/%s",
                             cred.product_key, cred.device_name);
                } else {
                    ESP_LOGW(TAG, "未配置阿里云三元组（NVS 与编译期均无效），可在设置页填写");
                }
            }

            aliyun_mqtt_config_t cfg = {
                .host = CONFIG_MZT_ALIYUN_BROKER,
                .port = CONFIG_MZT_ALIYUN_PORT,
                .use_tls = CONFIG_MZT_ALIYUN_USE_TLS != 0,
                .securemode = CONFIG_MZT_ALIYUN_SECUREMODE,
            };
            aliyun_mqtt_start(&cfg);
            ESP_LOGI(TAG, "网络时间已就绪，启动阿里云接入");
        }

        /* 维持云端连接：断开了就重建客户端并重新签名
           （签名带时间戳，重连时必须重算） */
        aliyun_mqtt_ensure_connected();

        /* 周期上报：把整机状态与 6 路温度打成一条 ALINK JSON 发出去。
           网页改了目标温度/开关/模式后，最多 5 秒内云端就能看到新值。 */
        if (now - last_mqtt >= MQTT_REPORT_INTERVAL_MS) {
            last_mqtt = now;
            esp_err_t err = aliyun_thing_report();
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGE(TAG, "阿里云上报失败: %s", esp_err_to_name(err));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(OLED_REFRESH_INTERVAL_MS));
    }
}
