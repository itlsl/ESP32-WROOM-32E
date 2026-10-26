/*
 * multi_zone_thermo —— 多路多温区温控（ESP32-WROOM-32E）
 *
 * 当前阶段：SSD1306 OLED 点亮 + 文字显示
 *   I2C:  SDA=GPIO21, SCL=GPIO22, 地址 0x3C
 *   库:   u8g2（单色 OLED 图形/字体库）
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "u8g2.h"

#define TAG "mzt"

#define I2C_BUS_PORT   0
#define PIN_NUM_SDA    21
#define PIN_NUM_SCL    22
#define OLED_HW_ADDR   0x3C
#define I2C_CLK_HZ     (400 * 1000)
#define I2C_TIMEOUT_MS 1000

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_oled_dev;

/* ---------- u8g2 的 I2C 字节传输回调 ---------- */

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
            ESP_LOGE(TAG, "I2C 设备添加失败");
            return 0;
        }
        ESP_LOGI(TAG, "OLED 设备已加入 I2C 总线 (addr=0x%02X)", OLED_HW_ADDR);
        break;
    }

    case U8X8_MSG_BYTE_START_TRANSFER:
        buf_idx = 0;
        break;

    case U8X8_MSG_BYTE_SET_DC:
        /* SSD1306 协议中 DC 位由控制字节承载，无需单独处理 */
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

/* ---------- u8g2 的 GPIO / 延时回调 ---------- */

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

/* ---------- 屏幕内容 ---------- */

static void draw_screen(u8g2_t *u8g2, int zone1_c, int zone2_c)
{
    char line[24];

    u8g2_ClearBuffer(u8g2);

    /* 顶部小标题 */
    u8g2_SetFont(u8g2, u8g2_font_5x7_tf);
    u8g2_DrawStr(u8g2, 2, 8, "MULTI-ZONE THERMO");

    /* 分隔线 */
    u8g2_DrawHLine(u8g2, 0, 11, 128);

    /* 大字标题 */
    u8g2_SetFont(u8g2, u8g2_font_ncenB14_tr);
    u8g2_DrawStr(u8g2, 22, 32, "HELLO!");

    /* 温区读数（占位数据，模拟多路温控的显示形态） */
    u8g2_SetFont(u8g2, u8g2_font_6x10_tf);
    snprintf(line, sizeof(line), "ZONE 1: %d.%d C", zone1_c / 10, zone1_c % 10);
    u8g2_DrawStr(u8g2, 2, 47, line);
    snprintf(line, sizeof(line), "ZONE 2: %d.%d C", zone2_c / 10, zone2_c % 10);
    u8g2_DrawStr(u8g2, 2, 59, line);

    u8g2_SendBuffer(u8g2);
}

void app_main(void)
{
    u8g2_t u8g2;

    ESP_LOGI(TAG, "初始化 I2C (SDA=GPIO%d, SCL=GPIO%d)", PIN_NUM_SDA, PIN_NUM_SCL);

    i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_BUS_PORT,
        .sda_io_num = PIN_NUM_SDA,
        .scl_io_num = PIN_NUM_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &s_i2c_bus));

    /* SSD1306 128x64 I2C */
    u8g2_Setup_ssd1306_i2c_128x64_noname_f(&u8g2, U8G2_R0,
                                          u8x8_byte_i2c_cb, u8x8_gpio_delay_cb);

    ESP_LOGI(TAG, "初始化显示控制器...");
    u8g2_InitDisplay(&u8g2);
    u8g2_SetPowerSave(&u8g2, 0);
    u8g2_ClearBuffer(&u8g2);
    u8g2_SendBuffer(&u8g2);
    ESP_LOGI(TAG, "显示控制器初始化完成");

    /* 刷新内容，顺便验证文字渲染 */
    for (int i = 0; i < 3; i++) {
        draw_screen(&u8g2, 253 + i, 261 + i);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    ESP_LOGI(TAG, "文字已显示到屏幕");
    fflush(stdout);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
