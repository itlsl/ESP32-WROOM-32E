/*
 * sht4x —— SHT4x 系列温湿度传感器驱动
 *
 * 协议要点：
 *   - 7 位地址 0x44，测量命令 0xFD（高精度，同时测温与湿度，耗时 15ms）
 *   - 读回 6 字节：温度 2 字节 + CRC、湿度 2 字节 + CRC，两段各自校验
 *   - 换算：T = -45 + 175 * raw / 65535，RH = -6 + 125 * raw / 65535
 */

#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"

#include "sht4x.h"

#define TAG "sht4x"

/* ---------------- 硬件与命令常量 ---------------- */

#define SHT4X_I2C_PORT       1                 /* 用 I2C1，与 OLED 的 I2C0 分开 */
#define SHT4X_PIN_SDA        4
#define SHT4X_PIN_SCL        5
#define SHT4X_I2C_HZ         (100 * 1000)      /* SHT4x 支持到 1MHz，100kHz 最稳 */
#define SHT4X_DEV_ADDR       0x44

#define SHT4X_CMD_MEASURE    0xFD              /* 高精度测温+湿度，15ms */
#define SHT4X_CMD_SOFT_RST   0x94

#define SHT4X_MEASURE_WAIT_MS 15               /* 高精度模式测量耗时 */
#define SHT4X_RESET_WAIT_MS  100               /* 软复位后等待传感器就绪 */
#define SHT4X_I2C_TIMEOUT_MS 100

#define SHT4X_SAMPLE_INTERVAL_MS 2000          /* 采样周期，与 NTC 采样周期一致 */
#define SHT4X_TASK_STACK      3072

/* 一次测量读回的字节数：T(2) + CRC(1) + RH(2) + CRC(1) */
#define SHT4X_RAW_LEN 6

/* ---------------- 模块内状态 ---------------- */

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static float s_last_temp;                     /* 最近一次有效温度（℃） */
static float s_last_rh;                       /* 最近一次有效湿度（%RH） */
static bool s_valid;                          /* 缓存里有没有有效读数 */
static bool s_announced;                      /* 「已就绪」日志只打一次 */

/**
 * SHT4x 的 CRC8：多项式 0x31，初值 0xFF，不反转、不异或输出。
 */
static uint8_t sht4x_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

/**
 * 发一条命令，并按需等待传感器把数据准备好。
 *
 * @param cmd       命令字
 * @param wait_ms   命令发出后需要等待的时间（高精度测量 15ms，软复位 1ms）
 */
static esp_err_t sht4x_send_cmd(uint8_t cmd, uint32_t wait_ms)
{
    esp_err_t err = i2c_master_transmit(s_dev, &cmd, 1, SHT4X_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(wait_ms));
    return ESP_OK;
}

/**
 * 做一次测量并换算成温湿度。
 *
 * CRC 校验不过时重试一次 —— 偶发的一字节误码值得再试一次；
 * 连错两次基本就是硬件或接线问题，直接报错让上层显示「--」。
 */
static esp_err_t sht4x_measure(float *temp_c, float *rh_pct)
{
    uint8_t raw[SHT4X_RAW_LEN];

    for (int attempt = 0; attempt < 2; attempt++) {
        esp_err_t err = sht4x_send_cmd(SHT4X_CMD_MEASURE, SHT4X_MEASURE_WAIT_MS);
        if (err != ESP_OK) {
            continue;
        }

        err = i2c_master_receive(s_dev, raw, sizeof(raw), SHT4X_I2C_TIMEOUT_MS);
        if (err != ESP_OK) {
            continue;
        }

        /* 温度段与湿度段各有自己的 CRC，任一段不过整帧作废 */
        if (sht4x_crc8(raw, 2) != raw[2] || sht4x_crc8(raw + 3, 2) != raw[5]) {
            continue;
        }

        uint16_t t_raw = (uint16_t)((raw[0] << 8) | raw[1]);
        uint16_t h_raw = (uint16_t)((raw[3] << 8) | raw[4]);

        *temp_c = -45.0f + 175.0f * ((float)t_raw / 65535.0f);
        *rh_pct = -6.0f + 125.0f * ((float)h_raw / 65535.0f);
        return ESP_OK;
    }

    return ESP_ERR_INVALID_RESPONSE;
}

/**
 * 采样任务入口：软复位一次，然后每 2 秒测一次并刷新缓存。
 *
 * 采样放在独立任务里：一次高精度测量要阻塞 15ms，
 * 挂在 httpd handler 或主循环上都会拖慢它们。
 */
static void sht4x_task(void *arg)
{
    bool first = true;

    while (true) {
        if (first) {
            first = false;
            /* 上电先软复位：让传感器回到确定状态，再开始测量 */
            sht4x_send_cmd(SHT4X_CMD_SOFT_RST, 1);
            vTaskDelay(pdMS_TO_TICKS(SHT4X_RESET_WAIT_MS));
        }

        float temp = 0.0f;
        float rh = 0.0f;
        esp_err_t err = sht4x_measure(&temp, &rh);

        portENTER_CRITICAL(&s_lock);
        s_valid = (err == ESP_OK);
        if (s_valid) {
            s_last_temp = temp;
            s_last_rh = rh;
        }
        portEXIT_CRITICAL(&s_lock);

        if (err == ESP_OK) {
            if (!s_announced) {
                s_announced = true;
                ESP_LOGI(TAG, "SHT4x 已就绪：温度 %.2f℃ 湿度 %.2f%%RH", temp, rh);
            }
        } else if (s_announced) {
            /* 只在曾经成功过之后才报警告，避免传感器没接时刷屏 */
            ESP_LOGW(TAG, "SHT4x 读取失败: %s", esp_err_to_name(err));
        }

        vTaskDelay(pdMS_TO_TICKS(SHT4X_SAMPLE_INTERVAL_MS));
    }
}

esp_err_t sht4x_init(void)
{
    i2c_master_bus_config_t bus_config = {
        .i2c_port = SHT4X_I2C_PORT,
        .sda_io_num = SHT4X_PIN_SDA,
        .scl_io_num = SHT4X_PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_config, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "创建 I2C 总线失败: %s", esp_err_to_name(err));
        return err;
    }

    i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SHT4X_DEV_ADDR,
        .scl_speed_hz = SHT4X_I2C_HZ,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_config, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "挂载 SHT4x 失败: %s", esp_err_to_name(err));
        return err;
    }

    if (xTaskCreate(sht4x_task, "sht4x", SHT4X_TASK_STACK, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "创建采样任务失败");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "SHT4x 已初始化（SDA=GPIO%d SCL=GPIO%d）", SHT4X_PIN_SDA, SHT4X_PIN_SCL);
    return ESP_OK;
}

bool sht4x_get_latest(float *temp_c, float *rh_pct)
{
    portENTER_CRITICAL(&s_lock);
    bool valid = s_valid;
    float t = s_last_temp;
    float h = s_last_rh;
    portEXIT_CRITICAL(&s_lock);

    if (!valid) {
        return false;
    }
    if (temp_c) {
        *temp_c = t;
    }
    if (rh_pct) {
        *rh_pct = h;
    }
    return true;
}
