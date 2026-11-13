/*
 * zone_ctrl —— 多路温控状态机实现
 *
 * 全机共用一个目标温度。加热判据带回差：低于「目标温度 - 模式回差」才开始加热，
 * 加热到目标温度才停止。回差由用户在网页 / 小程序里设（0~10℃，精度 0.1℃），
 * 默认自动 1℃ / 制热 0.5℃ / 节能 2℃。
 * 模式来自阿里云物模型的 mode 属性，设备只能加热，因此只有「自动」「制热」「节能」
 * 允许加热，其余模式一律停止全部加热。
 *
 * 目标温度 / 目标温度上限 / 模式 / 总开关是用户设定，会立刻写进 NVS（命名空间 mzt_ctrl），
 * 设备重启后自动恢复；实测温度与加热状态是运行时数据，不保存。
 */

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "relay.h"
#include "zone_ctrl.h"

#define TAG "zone_ctrl"

/* 目标温度初值：APP 还没下发前的安全值 */
#define DEFAULT_TARGET_C  25.0f

/* 持久化用的 NVS 位置：与 WiFi 凭据（mzt_wifi）分开，避免互相影响 */
#define CTRL_NVS_NAMESPACE "mzt_ctrl"
#define CTRL_NVS_KEY       "state"
/* 启用掩码单独放一个键：塞进上面的 blob 会改结构体尺寸，
   长度校验判旧数据非法，老设备一升级设定就全丢。独立键没这个问题，
   没有这个键就当六路全启用。 */
#define CTRL_NVS_KEY_ZONES "zones"

/* 各模式回差单独放一个键：塞进上面的 blob 会改结构体尺寸，
   长度校验判旧数据非法，老设备一升级设定就全丢。 */
#define CTRL_NVS_KEY_HYST  "hyst"

/* 回差（℃）的合法区间与默认值：起始加热阈值 = 目标温度 - 回差 */
#define HYST_MIN_C           0.0f
#define HYST_MAX_C           10.0f
#define HYST_DEFAULT_AUTO_C  1.0f
#define HYST_DEFAULT_HEAT_C  0.5f
#define HYST_DEFAULT_ECO_C   2.0f

/* 目标温度的绝对下限；上限由用户设定的 s_max_target 决定（见 ZONE_MAX_TARGET_*） */
#define TARGET_MIN_C  (-10.0f)

static zone_ctrl_state_t s_zone[ZONE_CTRL_COUNT];
static float s_target = DEFAULT_TARGET_C;
static float s_max_target = ZONE_MAX_TARGET_DEFAULT_C;
static int s_mode = ZONE_MODE_AUTO;
static bool s_power;

/* 启用的温室：bit0~bit5 对应通道 1~6，1 = 启用。
   没保存过就是六路全启用（老设备升级上来的情况）。 */
static uint32_t s_enabled = ZONE_ALL_MASK;

/* 各路的手动接管状态（调试用）。不存 NVS：重启必须回到自动，
   否则加热器可能被永久强制打开。 */
static zone_manual_t s_manual[ZONE_CTRL_COUNT];

/** 存进 NVS 的整机状态 */
typedef struct {
    float target;      /**< 目标温度（℃） */
    float max_target;  /**< 目标温度上限（℃） */
    int   mode;        /**< 模式码 */
    bool  power;       /**< 总开关 */
} ctrl_store_t;

/** 各模式回差（℃），单独存一个键 */
typedef struct {
    float auto_hyst;   /**< 自动模式回差 */
    float heat_hyst;   /**< 制热模式回差 */
    float eco_hyst;    /**< 节能模式回差 */
} hyst_store_t;

/* 各模式回差：起始加热阈值 = 目标温度 - 回差 */
static hyst_store_t s_hyst = {
    .auto_hyst = HYST_DEFAULT_AUTO_C,
    .heat_hyst = HYST_DEFAULT_HEAT_C,
    .eco_hyst  = HYST_DEFAULT_ECO_C
};

/** 自动、制热、节能允许加热，其余模式（制冷/通风）停止全部加热 */
static bool mode_allows_heat(int mode)
{
    return mode == ZONE_MODE_AUTO || mode == ZONE_MODE_HEAT || mode == ZONE_MODE_ECO;
}

/**
 * 各模式「开始加热」的阈值相对目标温度的偏移（℃）。
 *
 * 起始阈值 = 目标温度 - 回差。回差由用户在网页 / 小程序里设，默认：
 * 自动 1℃、制热 0.5℃、节能 2℃。
 */
static float mode_heat_offset(int mode)
{
    switch (mode) {
    case ZONE_MODE_AUTO: return s_hyst.auto_hyst;
    case ZONE_MODE_HEAT: return s_hyst.heat_hyst;
    case ZONE_MODE_ECO:  return s_hyst.eco_hyst;
    default:              return 0.0f;
    }
}

/** 模式码是否合法，用于校验从 NVS 读回来的值 */
static bool mode_is_valid(int mode)
{
    return mode == ZONE_MODE_AUTO || mode == ZONE_MODE_COLD || mode == ZONE_MODE_HEAT ||
           mode == ZONE_MODE_FAN || mode == ZONE_MODE_ECO;
}

/**
 * 把当前整机状态写进 NVS。
 *
 * 只在用户真的改了设定时调用（不是每次温控判定），所以 flash 写得不频繁。
 * 写失败只记日志，不影响温控功能本身。
 */
static void store_save(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CTRL_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 失败: %s", esp_err_to_name(err));
        return;
    }

    ctrl_store_t st = { .target = s_target, .max_target = s_max_target,
                        .mode = s_mode, .power = s_power };
    err = nvs_set_blob(h, CTRL_NVS_KEY, &st, sizeof(st));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存温控状态失败: %s", esp_err_to_name(err));
    }
}

/**
 * 从 NVS 读回上次保存的整机状态。
 *
 * @param out 读到的状态
 * @return true 表示读到且内容合法
 */
static bool store_load(ctrl_store_t *out)
{
    nvs_handle_t h;
    if (nvs_open(CTRL_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }

    size_t len = sizeof(*out);
    esp_err_t err = nvs_get_blob(h, CTRL_NVS_KEY, out, &len);
    nvs_close(h);

    /* 长度必须完全一致：旧固件的 blob 比现在的短，多出来的字段会是栈上的垃圾，
       宁可按「没有历史记录」回默认值，也不能拿随机数当上限。 */
    if (err != ESP_OK || len != sizeof(*out)) {
        return false;
    }
    /* NVS 里的数据可能来自旧版本固件，字段不合法就当没有，直接用默认值 */
    if (!mode_is_valid(out->mode) || out->target < TARGET_MIN_C ||
        out->target > ZONE_MAX_TARGET_MAX_C ||
        out->max_target < ZONE_MAX_TARGET_MIN_C || out->max_target > ZONE_MAX_TARGET_MAX_C) {
        ESP_LOGW(TAG, "NVS 里的状态不合法，忽略并使用默认值");
        return false;
    }
    return true;
}

/**
 * 把启用掩码写进 NVS。
 *
 * 与 store_save() 分开：改启用集合不该顺带重写整份整机状态，
 * 两边也各自容错，一个键写失败不影响另一个。
 */
static void store_save_zones(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CTRL_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 失败: %s", esp_err_to_name(err));
        return;
    }

    err = nvs_set_u8(h, CTRL_NVS_KEY_ZONES, (uint8_t)s_enabled);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存启用掩码失败: %s", esp_err_to_name(err));
    }
}

/**
 * 从 NVS 读回启用掩码。
 *
 * @return 掩码；没有记录（首次上电 / 从旧固件升上来）时返回六路全启用
 */
static uint32_t store_load_zones(void)
{
    nvs_handle_t h;
    if (nvs_open(CTRL_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return ZONE_ALL_MASK;
    }

    uint8_t m = 0;
    esp_err_t err = nvs_get_u8(h, CTRL_NVS_KEY_ZONES, &m);
    nvs_close(h);

    if (err != ESP_OK) {
        return ZONE_ALL_MASK;
    }
    /* 掩码 0（一路都不启用）是合法配置，不能当成「没记录」 */
    return (uint32_t)m & ZONE_ALL_MASK;
}

/**
 * 把各模式回差写进 NVS。
 *
 * 单独一个键：塞进 ctrl_store_t 会改 blob 尺寸，老设备升级后
 * 目标温度 / 模式 / 开关会被整块判为非法而丢失。
 */
static void store_save_hyst(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CTRL_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 失败: %s", esp_err_to_name(err));
        return;
    }

    err = nvs_set_blob(h, CTRL_NVS_KEY_HYST, &s_hyst, sizeof(s_hyst));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存回差设置失败: %s", esp_err_to_name(err));
    }
}

/**
 * 从 NVS 读回各模式回差。
 *
 * @param out 读到的回差
 * @return true 表示读到且内容合法
 */
static bool store_load_hyst(hyst_store_t *out)
{
    nvs_handle_t h;
    if (nvs_open(CTRL_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }

    size_t len = sizeof(*out);
    esp_err_t err = nvs_get_blob(h, CTRL_NVS_KEY_HYST, out, &len);
    nvs_close(h);

    if (err != ESP_OK || len != sizeof(*out)) {
        return false;
    }
    /* 超出区间就当没记录，用默认值 */
    if (out->auto_hyst < HYST_MIN_C || out->auto_hyst > HYST_MAX_C ||
        out->heat_hyst < HYST_MIN_C || out->heat_hyst > HYST_MAX_C ||
        out->eco_hyst  < HYST_MIN_C || out->eco_hyst  > HYST_MAX_C) {
        ESP_LOGW(TAG, "NVS 里的回差不合法，忽略并使用默认值");
        return false;
    }
    return true;
}

/**
 * 初始化温控状态机与继电器。
 *
 * 上电先从 NVS 恢复上次的目标温度/模式/开关（持久化，用户改过的设定不丢）；
 * 没有历史记录时用默认值：25℃、自动、开机 —— 上电即开机，温控逻辑立刻生效，
 * 低于目标温度的通道会吸合继电器。
 *
 * @return ESP_OK 成功
 */
esp_err_t zone_ctrl_init(void)
{
    memset(s_zone, 0, sizeof(s_zone));
    s_target = DEFAULT_TARGET_C;
    s_max_target = ZONE_MAX_TARGET_DEFAULT_C;
    s_mode = ZONE_MODE_AUTO;
    /* 出厂默认是关机：恢复出厂设置之后如果默认是开机，
       设备会立刻按 25℃ 开始加热 —— 没人看着的时候这很危险。 */
    s_power = false;
    s_enabled = ZONE_ALL_MASK;

    /* NVS 可能还没初始化过（zone_ctrl 比 wifi_prov 先跑），这里先确保它可用。
       重复调用 nvs_flash_init 是安全的。 */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err != ESP_OK && nvs_err != ESP_ERR_NVS_NO_FREE_PAGES &&
        nvs_err != ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS 初始化失败: %s", esp_err_to_name(nvs_err));
    }

    ctrl_store_t st;
    if (store_load(&st)) {
        s_target = st.target;
        s_max_target = st.max_target;
        /* 上限可能被调低过，目标温度不能留在上限之上 */
        if (s_target > s_max_target) {
            s_target = s_max_target;
        }
        s_mode = st.mode;
        s_power = st.power;
        ESP_LOGI(TAG, "恢复上次设定：目标 %.0f℃，上限 %.0f℃，模式 %d，%s",
                 s_target, s_max_target, s_mode, s_power ? "开机" : "关机");
    } else {
        ESP_LOGI(TAG, "无历史设定，使用默认值：目标 %.0f℃，上限 %.0f℃，模式 %d，%s",
                 s_target, s_max_target, s_mode, s_power ? "开机" : "关机");
        store_save();
    }

    s_enabled = store_load_zones();
    ESP_LOGI(TAG, "启用的温室掩码 0x%02x（%d 路）", (unsigned)s_enabled,
             __builtin_popcount(s_enabled));

    hyst_store_t hy;
    if (store_load_hyst(&hy)) {
        s_hyst = hy;
    }
    ESP_LOGI(TAG, "各模式回差：自动 %.1f℃ / 制热 %.1f℃ / 节能 %.1f℃",
             s_hyst.auto_hyst, s_hyst.heat_hyst, s_hyst.eco_hyst);

    ESP_ERROR_CHECK(relay_init());
    ESP_LOGI(TAG, "温控就绪：%d 路，按模式阈值回差加热", ZONE_CTRL_COUNT);
    return ESP_OK;
}

/**
 * 灌入各路实测温度并执行加热判定，直接驱动继电器。
 *
 * 判据带回差：低于「目标温度 - 模式偏移」才开始加热，加热到目标温度才停止；
 * 两者之间保持上一次的状态，避免在阈值附近反复吸合。
 *
 * @param temps 实测温度数组
 * @param n     有效路数（不足 ZONE_CTRL_COUNT 时其余路沿用上次的温度）
 */
void zone_ctrl_update(const float *temps, int n)
{
    bool allow = s_power && mode_allows_heat(s_mode);
    /* 起始加热阈值：低于它才开始加热 */
    float start_at = s_target - mode_heat_offset(s_mode);

    int m = (n < ZONE_CTRL_COUNT) ? n : ZONE_CTRL_COUNT;
    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        if (i < m) {
            s_zone[i].current = temps[i];
        }

        /* 未启用的温室完全不参与温控：优先级比手动接管还高，
           调试时强制开过的路也会在这里被断开。温度照常记下，
           调试页还能看到读数。 */
        if (!zone_ctrl_is_enabled(i)) {
            s_manual[i] = ZONE_MANUAL_AUTO;
            s_zone[i].heating = false;
            relay_set(i, false);
            continue;
        }

        /* 手动接管优先：调试时直接操作继电器，不看温度、模式、整机开关 */
        if (s_manual[i] == ZONE_MANUAL_ON) {
            s_zone[i].heating = true;
        } else if (s_manual[i] == ZONE_MANUAL_OFF) {
            s_zone[i].heating = false;
        } else if (!allow) {
            s_zone[i].heating = false;
        } else if (s_zone[i].current <= ZONE_TEMP_INVALID) {
            /* 读数无效（传感器没接好、采样失败）：宁可不加热，
               也不能拿一个错误温度去动作继电器 */
            s_zone[i].heating = false;
        } else if (s_zone[i].current < start_at) {
            /* 低于起始阈值：开始加热 */
            s_zone[i].heating = true;
        } else if (s_zone[i].current >= s_target) {
            /* 达到目标温度：停止加热 */
            s_zone[i].heating = false;
        } else {
            /* 落在 [起始阈值, 目标温度) 区间：保持上一次的状态。
               这就是回差 —— 加热到目标温度才停，掉到起始阈值以下才重新开始，
               不在阈值附近来回吸合。 */
        }

        if (s_zone[i].heating != relay_get(i)) {
            ESP_LOGI(TAG, "通道 %d 继电器 %s（实测 %.1f℃，起始 %.1f℃，目标 %.1f℃）",
                     i + 1, s_zone[i].heating ? "吸合加热" : "断开",
                     s_zone[i].current, start_at, s_target);
        }
        relay_set(i, s_zone[i].heating);
    }
}

/**
 * 设置整机目标温度。
 *
 * 只取整数：网页与云端 App 两条设置路径必须得到同一个值。
 *
 * @param target 目标温度（℃）
 */
void zone_ctrl_set_target(float target)
{
    /* 预设温度只取整数，APP 与网页两条设置路径一致 */
    float t = lroundf(target);
    /* 超过用户设的上限就截到上限：网页点「+」和 APP 下发都走这里 */
    if (t > s_max_target) {
        t = s_max_target;
    }
    if (t < TARGET_MIN_C) {
        t = TARGET_MIN_C;
    }
    s_target = t;
    /* 立刻落盘：掉电后还能恢复这次设定 */
    store_save();
}

/**
 * 取整机目标温度。
 *
 * @return 目标温度（℃）
 */
float zone_ctrl_get_target(void)
{
    return s_target;
}

/**
 * 设置目标温度上限。
 *
 * 上限本身限制在 ZONE_MAX_TARGET_MIN_C ~ ZONE_MAX_TARGET_MAX_C。
 * 调低到当前目标温度以下时，把目标温度一起拉下来，避免出现「目标高于上限」的中间态。
 *
 * @param max 上限（℃）
 */
void zone_ctrl_set_max_target(float max)
{
    float m = lroundf(max);
    if (m < ZONE_MAX_TARGET_MIN_C) {
        m = ZONE_MAX_TARGET_MIN_C;
    }
    if (m > ZONE_MAX_TARGET_MAX_C) {
        m = ZONE_MAX_TARGET_MAX_C;
    }
    s_max_target = m;

    if (s_target > s_max_target) {
        s_target = s_max_target;
    }
    store_save();
}

/**
 * 取目标温度上限。
 *
 * @return 上限（℃）
 */
float zone_ctrl_get_max_target(void)
{
    return s_max_target;
}

/**
 * 设置运行模式。
 *
 * @param mode 模式码（0 自动 / 2 制冷 / 3 制热 / 4 通风 / 5 节能）
 */
void zone_ctrl_set_mode(int mode)
{
    s_mode = mode;
    store_save();
}

/**
 * 取当前模式。
 *
 * @return 模式码
 */
int zone_ctrl_get_mode(void)
{
    return s_mode;
}

/**
 * 设置某个模式的回差。
 *
 * 回差 = 起始加热阈值相对目标温度的落后量：目标 27℃、回差 1.0℃
 * 就是在低于 26℃ 时才加热，加热到 27℃ 断开。
 *
 * 精度 0.1℃，超出 0 ~ 10℃ 的值会被截到区间内；设置后立刻存入 NVS。
 *
 * @param mode 模式码，只接受 0 自动 / 3 制热 / 5 节能
 * @param hyst 回差（℃）
 */
void zone_ctrl_set_hysteresis(int mode, float hyst)
{
    float *slot;

    switch (mode) {
    case ZONE_MODE_AUTO: slot = &s_hyst.auto_hyst; break;
    case ZONE_MODE_HEAT: slot = &s_hyst.heat_hyst; break;
    case ZONE_MODE_ECO:  slot = &s_hyst.eco_hyst;  break;
    default:
        ESP_LOGW(TAG, "模式 %d 没有回差设置，忽略", mode);
        return;
    }

    float v = roundf(hyst * 10.0f) / 10.0f;
    if (v < HYST_MIN_C) {
        v = HYST_MIN_C;
    }
    if (v > HYST_MAX_C) {
        v = HYST_MAX_C;
    }
    *slot = v;

    ESP_LOGI(TAG, "模式 %d 的回差设为 %.1f℃", mode, v);
    store_save_hyst();
}

/**
 * 取某个模式的回差。
 *
 * @param mode 模式码（0 自动 / 3 制热 / 5 节能）
 * @return 回差（℃）；制冷 / 通风模式返回 0
 */
float zone_ctrl_get_hysteresis(int mode)
{
    switch (mode) {
    case ZONE_MODE_AUTO: return s_hyst.auto_hyst;
    case ZONE_MODE_HEAT: return s_hyst.heat_hyst;
    case ZONE_MODE_ECO:  return s_hyst.eco_hyst;
    default:              return 0.0f;
    }
}

/**
 * 开关整机温控。
 *
 * 关闭时立即断开全部继电器；重新打开后由下一次温控判定决定是否加热。
 *
 * 「关 → 开」跳变时顺手清掉手动接管：重新打开整机温控就等于交回温控控制，
 * 否则调试期强制开着的那些路会一直按手动状态走，温度到了也不停。
 *
 * @param on true 开机，false 关机
 */
void zone_ctrl_set_power(bool on)
{
    bool was_on = s_power;
    s_power = on;

    if (!on) {
        for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
            /* 手动接管优先于整机开关：调试中强制开着的路保持吸合 */
            if (s_manual[i] == ZONE_MANUAL_ON) {
                continue;
            }
            s_zone[i].heating = false;
            relay_set(i, false);
        }
    } else if (!was_on) {
        for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
            if (s_manual[i] != ZONE_MANUAL_AUTO) {
                s_manual[i] = ZONE_MANUAL_AUTO;
                ESP_LOGI(TAG, "通道 %d 手动接管已解除，交回温控", i + 1);
            }
        }
        /* 继电器不在这动：该加热哪一路由下一次温控判定说了算（2 秒内） */
    }

    store_save();
}

/**
 * 取整机开关状态。
 *
 * @return true 已开机
 */
bool zone_ctrl_get_power(void)
{
    return s_power;
}

/**
 * 取某一路的温控状态。
 *
 * @param zone 通道序号（0 ~ ZONE_CTRL_COUNT-1）
 * @return 该路状态；序号越界返回 NULL
 */
const zone_ctrl_state_t *zone_ctrl_get(int zone)
{
    if (zone < 0 || zone >= ZONE_CTRL_COUNT) {
        return NULL;
    }
    return &s_zone[zone];
}

/**
 * 设置启用哪些温室。
 *
 * 刚被停用的路立刻断电并解除手动接管，不等下一次温控判定 ——
 * 用户在网页上取消勾选，继电器要当场松开，不能靠 2 秒后的轮询。
 *
 * @param mask bit0~bit5 对应通道 1~6
 */
void zone_ctrl_set_enabled_mask(uint32_t mask)
{
    s_enabled = mask & ZONE_ALL_MASK;

    for (int i = 0; i < ZONE_CTRL_COUNT; i++) {
        if (!zone_ctrl_is_enabled(i)) {
            s_manual[i] = ZONE_MANUAL_AUTO;
            s_zone[i].heating = false;
            relay_set(i, false);
        }
    }

    store_save_zones();
    ESP_LOGI(TAG, "启用的温室改为 0x%02x（%d 路）", (unsigned)s_enabled,
             __builtin_popcount(s_enabled));
}

/**
 * 取启用掩码。
 *
 * @return bit0~bit5 对应通道 1~6，1 = 启用
 */
uint32_t zone_ctrl_get_enabled_mask(void)
{
    return s_enabled;
}

/**
 * 某一路是否启用。
 *
 * @param zone 通道序号（0 ~ ZONE_CTRL_COUNT-1）
 * @return true 表示启用；序号越界返回 false（当作不存在，调用方不必再判越界）
 */
bool zone_ctrl_is_enabled(int zone)
{
    if (zone < 0 || zone >= ZONE_CTRL_COUNT) {
        return false;
    }
    return ((s_enabled >> zone) & 1u) != 0;
}

void zone_ctrl_set_manual(int zone, zone_manual_t mode)
{
    if (zone < 0 || zone >= ZONE_CTRL_COUNT) {
        return;
    }
    /* 未启用的温室在整机上等于不存在：不允许调试时把它点着 */
    if (!zone_ctrl_is_enabled(zone)) {
        ESP_LOGW(TAG, "通道 %d 未启用，忽略手动接管", zone + 1);
        return;
    }
    s_manual[zone] = mode;

    /* 立即执行，不等下一次温控判定（那是 2 秒后的事）：
       调试时点了按钮就要马上看到继电器动作。
       交回自动时不动继电器 —— 该不该加热由温控逻辑说了算，
       下一次判定（2 秒内）自然会给出正确结果。 */
    if (mode != ZONE_MANUAL_AUTO) {
        bool on = (mode == ZONE_MANUAL_ON);
        s_zone[zone].heating = on;
        relay_set(zone, on);
    }

    ESP_LOGI(TAG, "通道 %d 手动接管：%s", zone + 1,
             mode == ZONE_MANUAL_ON ? "强制加热" :
             mode == ZONE_MANUAL_OFF ? "强制断开" : "交回自动");
}

zone_manual_t zone_ctrl_get_manual(int zone)
{
    if (zone < 0 || zone >= ZONE_CTRL_COUNT) {
        return ZONE_MANUAL_AUTO;
    }
    return s_manual[zone];
}
