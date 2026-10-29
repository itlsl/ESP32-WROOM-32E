/*
 * temp_sensors —— 多路 NTC 温度采集实现
 *
 * 6 路 NTC 接在 ADC1 上（GPIO36/39/34/35/32/33，依次是温度通道 1~6，
 * 与继电器 GPIO13/14/27/17/18/19 一一对应同一个温室）。
 * 用 ADC1 而不是 ADC2 是必须的：ADC2 与 WiFi 射频共用，WiFi 工作时读不了。
 */

#include <math.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

#include "temp_sensors.h"

#define TAG "temp_sensors"

/* 开发板上还没画 NTC 分压电路，采样点是浮空的，真实读数没有意义。
   电路画好后把这个改成 0，即切换到真实采样。 */
#define TEMP_SENSOR_SIMULATE   1

/* NTC B395010K 参数 */
#define NTC_R25_OHMS      10000.0f
#define NTC_BETA          3950.0f
#define NTC_T0_K          298.15f

/* 分压上拉电阻（Ω）—— 待原理图确认 */
#define PULLUP_OHMS       10000.0f
#define VCC_MV            3300.0f

/* 12dB 量程下的粗略换算，仅在 eFuse 校准不可用时兜底。
   12dB 量程理论上限约 3.1V，取 3100mV 近似，换算精度够用。 */
#define RAW_FULL_SCALE    4095
#define MV_FULL_SCALE     3100

/* 通道顺序 = 温室顺序：通道 1~6 依次对应继电器 GPIO13/14/27/17/18/19 的那 6 个温室 */
static const adc_channel_t s_channels[TEMP_SENSOR_COUNT] = {
    ADC_CHANNEL_0,   /* GPIO36 —— 温室1 */
    ADC_CHANNEL_3,   /* GPIO39 —— 温室2 */
    ADC_CHANNEL_6,   /* GPIO34 —— 温室3 */
    ADC_CHANNEL_7,   /* GPIO35 —— 温室4 */
    ADC_CHANNEL_4,   /* GPIO32 —— 温室5 */
    ADC_CHANNEL_5,   /* GPIO33 —— 温室6 */
};

static const int s_gpios[TEMP_SENSOR_COUNT] = { 36, 39, 34, 35, 32, 33 };

static adc_oneshot_unit_handle_t s_unit;
static adc_cali_handle_t s_cali;

#if TEMP_SENSOR_SIMULATE
/**
 * 生成一路假温度：基准值 + 分钟级缓慢漂移 + 小抖动。
 *
 * 电路没画好之前，引脚是浮空的，真实读数毫无意义；模拟值带漂移和抖动，
 * 便于观察上报链路和温控判定的临界行为。
 */
static float simulate_temp(int idx)
{
    uint32_t ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    float base = 22.0f + 1.3f * idx;
    float drift = 1.2f * sinf((float)ms / 60000.0f + idx * 0.9f);
    float jitter = ((int)(esp_random() % 101) - 50) / 100.0f;   /* ±0.5 ℃ */
    return base + drift + jitter;
}
#else
/** 由 ADC 端电压换算 NTC 温度（℃），越界返回 -99 */
static float ntc_mv_to_temp(float mv)
{
    if (mv <= 1.0f || mv >= VCC_MV) {
        return -99.0f;
    }
    /* 反解分压：R_ntc = Rp * (VCC/V - 1) */
    float r_ntc = PULLUP_OHMS * (VCC_MV / mv - 1.0f);
    if (r_ntc <= 0.0f) {
        return -99.0f;
    }
    /* 贝塞尔方程 */
    float t_k = 1.0f / (1.0f / NTC_T0_K + logf(r_ntc / NTC_R25_OHMS) / NTC_BETA);
    return t_k - 273.15f;
}
#endif

/**
 * 配置 ADC1 与 6 个采集通道。
 *
 * eFuse 校准不可用时不报错，改用未校准的粗略换算继续工作。
 *
 * @return ESP_OK 成功
 */
esp_err_t temp_sensors_init(void)
{
    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
    };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_unit);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADC1 单元创建失败: %s", esp_err_to_name(err));
        return err;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    for (int i = 0; i < TEMP_SENSOR_COUNT; i++) {
        err = adc_oneshot_config_channel(s_unit, s_channels[i], &chan_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "GPIO%d 通道配置失败: %s", s_gpios[i], esp_err_to_name(err));
            return err;
        }
    }

    adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .default_vref = 1100,
    };
    err = adc_cali_create_scheme_line_fitting(&cali_cfg, &s_cali);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC 校准创建失败(%s)，改用未校准换算", esp_err_to_name(err));
        s_cali = NULL;
    }

    ESP_LOGI(TAG, "温度采集就绪：%d 路 ADC1（模拟模式=%d）",
             TEMP_SENSOR_COUNT, TEMP_SENSOR_SIMULATE);
    return ESP_OK;
}

/**
 * 读出各路温度（℃）。
 *
 * 单路采样失败不影响其它路，失败的那路填 -99 表示无效。
 *
 * @param out  接收数组，长度至少为 max
 * @param max  最多读几路（实际路数上限为 TEMP_SENSOR_COUNT）
 * @return 实际写入 out 的路数
 */
int temp_sensors_read(float *out, int max)
{
    if (out == NULL) {
        return 0;
    }

    int n = (max < TEMP_SENSOR_COUNT) ? max : TEMP_SENSOR_COUNT;
    for (int i = 0; i < n; i++) {
#if TEMP_SENSOR_SIMULATE
        out[i] = simulate_temp(i);
#else
        int mv = 0;
        esp_err_t err;
        if (s_cali) {
            err = adc_oneshot_get_calibrated_result(s_unit, s_cali, s_channels[i], &mv);
        } else {
            int raw = 0;
            err = adc_oneshot_read(s_unit, s_channels[i], &raw);
            mv = raw * MV_FULL_SCALE / RAW_FULL_SCALE;
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "GPIO%d 采样失败: %s", s_gpios[i], esp_err_to_name(err));
            out[i] = -99.0f;
            continue;
        }
        out[i] = ntc_mv_to_temp((float)mv);
#endif
    }
    return n;
}
