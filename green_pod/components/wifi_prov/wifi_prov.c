/*
 * wifi_prov —— WiFi 连接与配网
 *
 * 两条并行的配网路径（官方 protocomm BLE + 自建 SoftAP 网页）最终收敛到同一份凭据，
 * 凭据存 NVS 命名空间 mzt_wifi 的键 cred，采用「先试后存」：真的连上才落盘。
 *
 * 关键约定：
 *   - 断网后无限退避重连（1→2→4→8→16→30 秒封顶）；连续断网超过 10 秒自动开「备用热点」
 *     （只开 SoftAP + captive DNS，不启 BLE 配网），期间继续重连原网络，拿到 IP 自动关掉。
 *   - 「本地模式」是用户主动选的持久状态（NVS 标志）：设备不连任何路由器，只开自己的热点，
 *     用户连上热点用管理口令登录后本地控温。它与「备用热点」不同，备用热点是断网时的临时回退。
 *   - captive DNS 服务器必须绑定热点自身的地址而不是 0.0.0.0，否则连上路由器后域名解析也被劫持。
 *   - ESP32 经典款只有一颗射频，AP 与 STA 共用，扫描时 SoftAP 发不出信标，会让连着热点的
 *     客户端掉线，所以扫描一次只扫一轮。
 *   - esp_wifi_set_mode() 在 STA 正在连接时返回 ESP_ERR_WIFI_CONN，不能对它用 ESP_ERROR_CHECK。
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "network_provisioning/manager.h"
#include "network_provisioning/scheme_ble.h"

#include "wifi_prov.h"
#include "captive_dns.h"

#define TAG "wifi_prov"

/* ---- 配网热点参数 ---- */
/* 固定名字：用户重连热点时靠 SSID 认出是哪台设备，不随每次启动变化 */
#define PROV_AP_SSID         "multi-zone-thermo"
#define PROV_AP_PASSWORD     ""        /* 空 = 开放热点，方便手机直接连 */
#define PROV_AP_MAX_CONN     4         /* 手机 + 电脑 + 调试工具够用，再多没有意义 */
/* 信道 6：实测周围热点里 ch1 有 3 个、ch11 有 3 个，ch6 只有 1 个。
 * ESP32 的 SoftAP beacon 在拥挤信道上丢失率高，会出现「发得出去但手机扫不到」。 */
#define PROV_AP_CHANNEL      6

/* ---- 凭据存储 ---- */
/* 单独命名空间，与其它模块的 NVS 数据隔离，避免互相擦除 */
#define CREDS_NVS_NAMESPACE  "mzt_wifi"
#define CREDS_NVS_KEY        "cred"      /* 单个 blob，存 ssid + password 结构体 */
/* 本地模式标志：u8，1 = 只开热点不联网。同命名空间，同一份「网络状态」的归属 */
#define LOCAL_NVS_KEY        "local"

/* ---- 重连退避 ---- */
/* 两段式节奏：
   前 3 次按 1→2→4 秒快速重试，覆盖「路由器抖一下就恢复」的瞬断；
   第 4 次起固定 60 秒一次 —— 每次重连都要占用射频几秒到十几秒
   （扫描 + 关联超时 + DHCP），间隔太短会把射频占死，
   连着热点的手机会判定 AP 失联而掉线，用户连热点都连不稳、选不了使用方式。 */
#define RETRY_MIN_MS         1000   /* 首次重试间隔 1 秒 */
#define RETRY_FAST_STEPS     3      /* 快速重试次数：1→2→4 秒 */
#define RETRY_STEADY_MS      60000  /* 稳态重连间隔 60 秒 */
#define RETRY_POLL_MS        1000   /* 重连任务的轮询周期 */
/* 断网多久后开备用热点，供「密码被改 / 路由器改名」时重新填凭据。
   注意：开热点不中断重连，路由器恢复后设备照样自动切回 STA。
   10 秒：断网后头 1+2+4 秒共 3 次重连机会留给路由器，仍失败就开热点，
   用户不用盯着屏幕等半分钟。 */
#define FALLBACK_AP_GRACE_MS 10000

/* 让路窗口：热点被收掉后，留给 STA 独占射频跑完一次完整连接 + DHCP 的时间。
   单射频下热点开着时 STA 常常「关联上了却拿不到 IP」，只有把热点收掉这段时间
   它才连得上 —— 路由器恢复后能自动切回联网靠的就是这个窗口。 */
#define FALLBACK_STA_YIELD_MS  8000
/* 让路窗口内的重连间隔上限：窗口只有 8 秒，退避还是 30 秒的话一次都试不完。 */
#define YIELD_RETRY_MAX_MS     3000
/* 找已保存网络信道时一次扫多少个 AP 记录 */
#define SCAN_CHAN_LOOKUP_MAX   16

/* ---- BLE 配网服务标识 ---- */
/* 服务名与密钥必须与手机端 Espressif App 里的配置一致，否则 BLE 配不上 */
#define PROV_SERVICE_NAME    "mzt_thermo"
#define PROV_SERVICE_KEY     "mzt-thermo-key"

static wifi_prov_state_cb_t s_on_state;
static void *s_on_state_ctx;

static bool s_connected;
static bool s_provisioning;          /* 是否处于配网模式 */
static int  s_retry_count;
static int  s_last_reason;
static uint32_t s_disconnected_at;   /* 本次断开的时刻（ms），0 表示目前连着 */
static bool s_fallback_ap;           /* 备用热点（断网回退）是否已开 */
static volatile uint32_t s_ap_yield_until; /* 让路窗口截止时刻（ms），0 = 不在窗口 */
static volatile bool s_force_try;      /* 有连接尝试要立刻发起，不等退避 */
static volatile bool s_switching;    /* 正在切换 WiFi，重连任务要避让 */
static bool s_local_mode;            /* 本地模式：只开热点，不连路由器（持久标志） */
/* 待生效的凭据：新网络真的连上了才写进 NVS。连不上就丢弃，
   NVS 里原来的凭据保持可用，设备能回滚回原网络。 */
static char s_pending_ssid[33];
static char s_pending_password[64];
static bool s_ble_prov_running;
static char s_ip[16] = "0.0.0.0";
/* 板子 AP 的预置凭据：由调用方在启动时传入。
   不写进本组件的 NVS —— ESP-IDF 自己那份 STA 配置已经存了一份，重连与
   「恢复出厂设置」都不受影响。 */
static char s_preset_ssid[33];
static char s_preset_password[64];

/** 取当前时刻（毫秒），基于 FreeRTOS tick 单调递增，可直接相减算时间差。 */
static uint32_t now_ms(void)
{
    return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

/* ------------------------------------------------------------------ */
/* 凭据存取                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char ssid[33];
    char password[64];
} creds_t;

/**
 * 把 SSID/密码写入 NVS，覆盖旧值。
 *
 * 覆盖后原来那份能用的凭据就没了，所以正常的切换流程里只在确认连上新网络之后才调用。
 */
static esp_err_t creds_save(const char *ssid, const char *password)
{
    creds_t c;
    memset(&c, 0, sizeof(c));
    strncpy(c.ssid, ssid ? ssid : "", sizeof(c.ssid) - 1);
    strncpy(c.password, password ? password : "", sizeof(c.password) - 1);

    nvs_handle_t h;
    esp_err_t err = nvs_open(CREDS_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, CREDS_NVS_KEY, &c, sizeof(c));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/**
 * 从 NVS 读出凭据。
 *
 * @param out  读到的凭据
 * @return ESP_OK 表示读到了；命名空间或键不存在时返回对应错误码
 */
static esp_err_t creds_load(creds_t *out)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CREDS_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }
    size_t len = sizeof(*out);
    err = nvs_get_blob(h, CREDS_NVS_KEY, out, &len);
    nvs_close(h);
    return err;
}

/* ------------------------------------------------------------------ */
/* 本地模式标志                                                        */
/* ------------------------------------------------------------------ */

/**
 * 写本地模式标志到 NVS。
 *
 * 标志存在 NVS 而不是只在内存里：用户选了就该一直生效，重启后设备仍然只开热点，
 * 不能悄悄又跑去连路由器。
 *
 * @param on  true = 本地模式
 */
static void local_flag_save(bool on)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CREDS_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS %s 失败: %s", CREDS_NVS_NAMESPACE, esp_err_to_name(err));
        return;
    }
    uint8_t v = on ? 1 : 0;
    err = nvs_set_u8(h, LOCAL_NVS_KEY, v);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "写本地模式标志失败: %s", esp_err_to_name(err));
    }
}

/**
 * 读本地模式标志。
 *
 * 读不到（从没写过）就是 false —— 默认联网。
 */
static bool local_flag_load(void)
{
    nvs_handle_t h;
    if (nvs_open(CREDS_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    uint8_t v = 0;
    esp_err_t err = nvs_get_u8(h, LOCAL_NVS_KEY, &v);
    nvs_close(h);
    return err == ESP_OK && v != 0;
}

/* ------------------------------------------------------------------ */
/* SoftAP 启停                                                          */
/* ------------------------------------------------------------------ */

/** 把配网热点（SoftAP）的地址设成固定 IP。
 *
 * 默认的 AP 地址是 192.168.4.1，DHCP server 的地址池是按这个网关推算的，
 * 所以必须「停 DHCP → 设静态 IP → 重启 DHCP」，否则手机拿到的还是旧网段的地址。
 *
 * 只需在创建 AP netif 之后调一次，之后开多少次热点都是这个地址。
 *
 * @return ESP_OK 表示设置成功 */
static esp_err_t ap_set_static_ip(void)
{
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap == NULL) {
        ESP_LOGE(TAG, "找不到 AP netif，热点地址保持默认值");
        return ESP_ERR_NOT_FOUND;
    }

    /* DHCP 没起时 stop 直接返回 ESP_OK，不用判 */
    esp_netif_dhcps_stop(ap);

    esp_netif_ip_info_t ip;
    memset(&ip, 0, sizeof(ip));
    ip.ip.addr      = esp_ip4addr_aton(WIFI_PROV_AP_IP);
    ip.netmask.addr = esp_ip4addr_aton(WIFI_PROV_AP_NETMASK);
    ip.gw.addr      = esp_ip4addr_aton(WIFI_PROV_AP_IP);

    esp_err_t err = esp_netif_set_ip_info(ap, &ip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "设置热点 IP 失败: %s", esp_err_to_name(err));
        return err;
    }

    /* DHCP server 以 netif 当前地址作网关和地址池起点，必须在改完 IP 之后重启 */
    err = esp_netif_dhcps_start(ap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "重启热点 DHCP 失败: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "配网热点地址已设为 %s/%s", WIFI_PROV_AP_IP, WIFI_PROV_AP_NETMASK);
    return ESP_OK;
}

/** 开启 SoftAP 热点，成功返回 true。
 *
 * 模式切到 APSTA，STA 那一侧不受影响，路由器随时可能连回来。
 *
 * 失败不 abort：备用热点的调用点在「STA 还在重连」的场景下，
 * esp_wifi_set_mode 可能返回 ESP_ERR_WIFI_CONN（驱动正在连接），
 * 用 ESP_ERROR_CHECK 会直接复位设备。
 *
 * @param channel 热点信道；断网回退时要跟路由器同信道，见 fallback_ap_start()
 * @return 热点已开返回 true，失败返回 false（保持原状态） */
static bool ap_start(uint8_t channel)
{
    wifi_config_t ap_cfg = {
        .ap = {
            .ssid = PROV_AP_SSID,
            .ssid_len = strlen(PROV_AP_SSID),
            .channel = channel,
            .max_connection = PROV_AP_MAX_CONN,
            .authmode = WIFI_AUTH_OPEN,
            .ssid_hidden = 0,
        },
    };

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "切换到 APSTA 模式失败: %s", esp_err_to_name(err));
        return false;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "设置 SoftAP 配置失败: %s", esp_err_to_name(err));
        return false;
    }

    /* 开热点时再设一次：此时网卡已经 up，地址和 DHCP 网关能立刻换成新的 */
    ap_set_static_ip();

    /* 读回确认配置真的生效了 */
    wifi_config_t readback = { 0 };
    if (esp_wifi_get_config(WIFI_IF_AP, &readback) == ESP_OK) {
        ESP_LOGI(TAG, "SoftAP 已开启: ssid=\"%s\" len=%d ch=%d auth=%d hidden=%d",
                 (char *)readback.ap.ssid, readback.ap.ssid_len,
                 readback.ap.channel, readback.ap.authmode, readback.ap.ssid_hidden);
    } else {
        ESP_LOGI(TAG, "SoftAP 配网热点已开启: %s  (IP %s)", PROV_AP_SSID, WIFI_PROV_AP_IP);
    }
    return true;
}

/** 关闭 SoftAP 热点，成功返回 true。
 *
 * 切回纯 STA 模式，AP 接口随之关闭。
 *
 * @return 已切回 STA 返回 true；失败保持原状态，由调用方决定是否重试 */
static bool ap_stop(void)
{
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "切回 STA 模式失败: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "SoftAP 配网热点已关闭");
    return true;
}

/** 让 DHCP 把 DNS 服务器指向我们自己，手机的 captive portal 探测才能落到配网页。
 *
 * 只改 AP 侧的 netif：STA 连上路由器后仍然从路由器拿 DNS，不受影响。 */
static void dhcp_set_dns_to_ap(void)
{
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap == NULL) {
        ESP_LOGW(TAG, "找不到 AP netif，无法设置 DHCP DNS");
        return;
    }
    esp_netif_dns_info_t dns = { 0 };
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = esp_ip4addr_aton(CAPTIVE_DNS_AP_IP);
    esp_err_t err = esp_netif_set_dns_info(ap, ESP_NETIF_DNS_MAIN, &dns);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "设置 DHCP DNS 失败: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "DHCP 下发的 DNS 已指向 %s", CAPTIVE_DNS_AP_IP);
    }
}

/* ------------------------------------------------------------------ */
/* 备用热点（断网回退）                                                */
/* ------------------------------------------------------------------ */

/** STA 是否已经关联上 AP（关联成功但还没拿到 IP 也算）。
 *
 * 用它区分「路由器真的不在了」和「只是慢」，避免网络其实已经回来却被去打断。 */
static bool sta_is_associated(void)
{
    wifi_ap_record_t info;
    return esp_wifi_sta_get_ap_info(&info) == ESP_OK;
}

/** 扫一遍网，找出已保存 SSID 所在的信道。
 *
 *  ESP32 是单射频，SoftAP 与 STA 共用一颗天线。两者不在同一信道时射频要来回跳，
 *  STA 会「关联成功了却拿不到 DHCP 地址」。把热点挪到路由器所在的信道，
 *  两边共用一个信道，热点可以一直开着，STA 也能正常拿到 IP。
 *
 *  扫不到就用默认信道（PROV_AP_CHANNEL），不阻塞流程。
 *
 * @param out_ch 找到时写入信道
 * @return 找到返回 true，扫不到返回 false */
static bool find_saved_ssid_channel(uint8_t *out_ch)
{
    /* 目标 SSID：预置直连模式下就是固件里预置的那个板子 AP，
       不能用 NVS 里的旧凭据 —— 那是上次配过的别的网络，跟板子 AP 没关系，
       照着它找信道会把热点开到一个跟板子 AP 不同的信道上。 */
    char saved_ssid[33];
    const char *target;

    if (s_preset_ssid[0] != '\0') {
        target = s_preset_ssid;
    } else {
        creds_t c;
        if (creds_load(&c) != ESP_OK || c.ssid[0] == '\0') {
            return false;
        }
        strncpy(saved_ssid, c.ssid, sizeof(saved_ssid) - 1);
        saved_ssid[sizeof(saved_ssid) - 1] = '\0';
        target = saved_ssid;
    }

    /* 缓冲区放静态区：wifi_ap_record_t 一个 112 字节，16 个就是 1.8KB，
       放栈上会直接爆掉 retry_task 的 3KB 任务栈。全文件只有这一处用。 */
    static wifi_ap_record_t recs[SCAN_CHAN_LOOKUP_MAX];
    int n = wifi_prov_scan(recs, SCAN_CHAN_LOOKUP_MAX);
    for (int i = 0; i < n; i++) {
        if (strcmp((const char *)recs[i].ssid, target) == 0) {
            *out_ch = recs[i].primary;
            ESP_LOGI(TAG, "目标网络 \"%s\" 在信道 %d，热点跟随该信道", target, recs[i].primary);
            return true;
        }
    }

    ESP_LOGW(TAG, "扫不到目标网络 \"%s\"，热点用默认信道 %d", target, PROV_AP_CHANNEL);
    return false;
}

/* 附近 AP 诊断任务是否在跑：避免反复断开时重复创建 */
static volatile bool s_scan_diag_running;
/* 诊断扫描一轮只做一次：连续失败时每断一次都会再触发一轮，
   而扫描占着射频，STA 关联根本抢不过 —— 现场表现是掉线后十几分钟连不回来。
   连上之后清零，下一次掉线还能再诊断。 */
static volatile bool s_scan_diag_done;
/* 连续失败多少次后才启动附近 AP 诊断：前几次留给纯 STA 关联 */
#define SCAN_DIAG_AFTER_FAILS 3
/* 预置直连每一轮等多久算失败：关联 + 拿 DHCP 地址通常几秒就够 */
#define PRESET_CONNECT_TIMEOUT_MS 15000
/* 预置直连任务是否已启动过 */
static volatile bool s_preset_connect_started;
/* 预置的 STA 配置是否已就位：没就位之前后台重连不能动，否则会拿着旧配置
   去连，把 STA 占在「连接中」状态，挡住预置直连的 set_config */
static volatile bool s_preset_ready;

static bool sta_apply_preset(const char *ssid, const char *password, int attempt);
static void fallback_ap_start(void);

/** 等一次关联的结果：连上了返回 true，超时返回 false。 */
static bool wait_for_connect(uint32_t timeout_ms)
{
    uint32_t t0 = now_ms();
    while (now_ms() - t0 < timeout_ms) {
        if (s_connected) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return false;
}

/**
 * 预置直连 worker：串行完成「选方式 → 关联 → 失败换方式重试」全过程。
 *
 * **必须串行，不能每个 attempt 起一个任务**：两个任务并发会互相顶掉配置
 * （一个写无密码、一个写带密码，最终 esp_wifi 里留下哪一份取决于时序，
 * 不可控）。这里用一个任务跑完整个流程，期间后台重连避让
 * （`s_preset_ready` 为假），配置由这个任务独占。
 */
static void preset_connect_task(void *arg)
{
    (void)arg;

    /* 等 STA 接口就绪：set_mode(STA) 之后射频刚切过来，立刻扫描会得到
       0 个热点，set_config 也会返回 ESP_ERR_WIFI_STATE。 */
    vTaskDelay(pdMS_TO_TICKS(300));

    for (int attempt = 0; attempt < 2; attempt++) {
        /* 用户正在切换网络就撒手：别把人家刚提交的配置顶掉 */
        if (s_switching || s_pending_ssid[0] != '\0') {
            ESP_LOGW(TAG, "检测到用户正在切换网络，放弃预置直连");
            break;
        }

        if (!sta_apply_preset(s_preset_ssid, s_preset_password, attempt)) {
            ESP_LOGE(TAG, "预置直连配置写入失败，开备用热点留个入口");
            fallback_ap_start();
            break;
        }

        if (wait_for_connect(PRESET_CONNECT_TIMEOUT_MS)) {
            ESP_LOGI(TAG, "预置直连成功");
            s_preset_ready = true;
            vTaskDelete(NULL);
            return;
        }
        ESP_LOGW(TAG, "预置 AP 第 %d 次关联失败", attempt + 1);
    }

    /* 交回后台重连（它会用当前 esp_wifi 里的配置继续试） */
    s_preset_ready = true;
    vTaskDelete(NULL);
}

/** 把 wifi_auth_mode_t 的枚举值翻成可读名字，用于诊断日志。 */
static const char *authmode_text(wifi_auth_mode_t mode)
{
    switch (mode) {
        case WIFI_AUTH_OPEN:        return "OPEN";
        case WIFI_AUTH_WEP:         return "WEP";
        case WIFI_AUTH_WPA_PSK:     return "WPA_PSK";
        case WIFI_AUTH_WPA2_PSK:    return "WPA2_PSK";
        case WIFI_AUTH_WPA_WPA2_PSK:return "WPA/WPA2_PSK";
        case WIFI_AUTH_WPA3_PSK:    return "WPA3_PSK";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3_PSK";
        default:                    return "其它";
    }
}

/**
 * 附近 AP 诊断：连不上的时候，把空口上扫到的 AP 全打出来。
 *
 * 关联失败的 reason code 只说「没找到这个 AP」，不说「看到了什么」。
 * 排查「板子明明开着热点，设备却关联不上」时，需要知道那个 SSID 到底在不在
 * 空口上、在哪个信道、信号多强、宣告的加密方式是什么 —— 这几样直接决定往哪查
 * （是驱动没发信标，还是信标发在了别的信道，还是加密方式对不上）。
 *
 * **扫到目标 AP 就退出**：ESP32 是一颗射频，扫描期间 STA 没法关联，
 * 诊断扫描跑得越勤，关联越难成功。目标都看见了还连不上，问题不在「看不见」，
 * 该让出射频给关联。
 */
static void scan_diag_task(void *arg)
{
    (void)arg;
    static wifi_ap_record_t recs[SCAN_CHAN_LOOKUP_MAX];

    for (int round = 0; round < 3 && !s_connected; round++) {
        int n = wifi_prov_scan(recs, SCAN_CHAN_LOOKUP_MAX);
        bool found_target = false;

        if (n > 0) {
            for (int i = 0; i < n; i++) {
                const wifi_ap_record_t *r = &recs[i];
                ESP_LOGI(TAG, "附近 AP: \"%s\" ch%d RSSI %d 加密 %s "
                         "bssid %02x:%02x:%02x:%02x:%02x:%02x",
                         (const char *)r->ssid, r->primary, r->rssi,
                         authmode_text(r->authmode),
                         r->bssid[0], r->bssid[1], r->bssid[2],
                         r->bssid[3], r->bssid[4], r->bssid[5]);
                if (s_preset_ssid[0] != '\0' &&
                    strcmp((const char *)r->ssid, s_preset_ssid) == 0) {
                    found_target = true;
                }
            }
        } else {
            ESP_LOGW(TAG, "附近 AP 扫描失败或无结果");
        }

        if (found_target) {
            ESP_LOGI(TAG, "目标 AP \"%s\" 可见，停止诊断扫描，把射频让给关联",
                     s_preset_ssid);
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(10000));
    }

    s_scan_diag_running = false;
    s_scan_diag_done = true;
    vTaskDelete(NULL);
}

/** 断网超时后的备用热点：只开 SoftAP + captive DNS，不启 BLE 配网。
 *
 *  BLE 那套在「已配网之后回退」这条路上从没跑过，而 network_prov_mgr_* 用的是
 *  ESP_ERROR_CHECK —— 一旦失败就是 abort 复位，风险不值当。
 *  用户在这张热点上照样能用网页重新填凭据。
 *
 *  开热点不中断后台的重连：路由器恢复后设备照样自动切回 STA。 */
static void fallback_ap_start(void)
{
    if (s_fallback_ap || s_provisioning) {
        return;
    }

    /* 重连可能正在进行：先断开让驱动退出 connecting 状态，
     * 否则 esp_wifi_set_mode 会返回 ESP_ERR_WIFI_CONN。 */
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));

    /* 热点信道跟路由器对齐：同信道时 STA 才拿得到 DHCP，
       热点才能常开而不拖累后台重连。 */
    uint8_t channel = PROV_AP_CHANNEL;
    find_saved_ssid_channel(&channel);

    if (!ap_start(channel)) {
        ESP_LOGE(TAG, "备用热点开启失败");
        return;
    }
    captive_dns_start();
    dhcp_set_dns_to_ap();
    s_fallback_ap = true;
    ESP_LOGW(TAG, "已开启备用热点 %s（%s），后台仍在重连原网络", PROV_AP_SSID, WIFI_PROV_AP_IP);
}

/** 关闭备用热点（路由器回来了就没必要再开着）。
 *
 * 关不掉时保持 s_fallback_ap 标记，留给下一次拿到 IP 时再关。 */
static void fallback_ap_stop(void)
{
    if (!s_fallback_ap) {
        return;
    }
    captive_dns_stop();
    if (!ap_stop()) {
        return;     /* 关不掉就保持标记，等下次再关 */
    }
    s_fallback_ap = false;
    ESP_LOGI(TAG, "备用热点已关闭");
}

/* ------------------------------------------------------------------ */
/* STA 连接                                                             */
/* ------------------------------------------------------------------ */

/**
 * 发起一次 STA 连接。
 *
 * 统一收口，所有连接尝试都走这里，避免各处漏掉同样的设置。
 */
static void sta_connect(void)
{
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN && err != ESP_ERR_WIFI_STATE) {
        ESP_LOGW(TAG, "esp_wifi_connect 失败: %s", esp_err_to_name(err));
    }
}

/**
 * 用 esp_wifi 里已保存的 STA 配置发起一次连接。
 *
 * 开机时凭据可能来自 esp_wifi 自己的 NVS，所以先把读回来的配置重新 set 一遍，
 * 保证 esp_wifi_connect() 用的是最新那一份。
 */
static void sta_start_connect(void)
{
    /* 本地模式明确不要联网：esp_wifi 里可能还留着旧网络的 STA 配置，
       不拦住的话 STA_START 事件会把它连上，用户选的「不联网」就形同虚设。 */
    if (s_local_mode) {
        return;
    }

    /* 预置直连模式下，连接由 sta_apply_preset 发起 —— 它得先扫描才知道
       目标 AP 用不用密码。这里必须让开，否则会用还没设好的配置去连，
       而且 set_config 会撞上「STA 正在连接」而失败。 */
    if (s_preset_ssid[0] != '\0') {
        return;
    }

    wifi_config_t cfg = { 0 };
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK && cfg.sta.ssid[0] != '\0') {
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
        sta_connect();
    }
}

/**
 * 改写 STA 配置并立即发起连接。
 *
 * PMF 一律不宣告（capable=false）：PMF 是 WPA3 的可选增强，板子 AP 没开
 * ieee80211w。宣告了 PMF 但对端不支持时，某些组合会让握手起不来。
 *
 * threshold.authmode 一律设成 WIFI_AUTH_OPEN —— 它的含义是「扫描结果不过滤加密方式，
 * 允许关联任意加密的 AP」，**不是**「用开放方式连」。
 * 之前设成 WPA2_PSK 时踩过坑：那个值会在**扫描阶段**就把加密方式对不上的 BSS 丢掉，
 * 现场表现是「诊断扫描明明看见这个热点，esp_wifi_connect 却一直报 NO_AP_FOUND」。
 * 密码照旧带上，实际握手仍按 AP 宣告的方式走。
 */
static bool sta_apply(const char *ssid, const char *password)
{
    wifi_config_t cfg = { 0 };
    bool has_password = (password != NULL && password[0] != '\0');

    strncpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, password ? password : "", sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = false;
    cfg.sta.pmf_cfg.required = false;

    /* 不用 ESP_ERROR_CHECK：STA 正在连接时 set_config 会返回 ESP_ERR_WIFI_CONN，
       用 ESP_ERROR_CHECK 就是直接 abort 复位。失败只记日志，由调用方决定重试。 */
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "设置 STA 配置失败（%s）: %s", ssid, esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "已配置 WiFi: %s（%s）", ssid,
             has_password ? "WPA2" : "开放网络");
    return true;
}

/**
 * 按目标 AP 实际宣告的加密方式决定怎么连。
 *
 * 为什么不能一律用「WPA2 + 密码」：
 * STA 配置里的 threshold.authmode 会在**扫描阶段**过滤掉加密方式对不上的 BSS。
 * 这个板子 AP 的 beacon，ESP32 有时读不出 RSN IE（读成 OPEN），于是：
 *   - 阈值设 WPA2_PSK → 扫描阶段就把这个 BSS 丢掉 → esp_wifi_connect 报 NO_AP_FOUND
 *   - 阈值设 OPEN + 带密码 → ESP-IDF 觉得「密码长度像 WPA2」，自动把阈值改回 WPA2_PSK
 *     （日志：Password length matches WPA2 standards, authmode threshold changes）
 *     → 还是被丢掉
 * 于是唯一能走到关联阶段的组合是「阈值 OPEN + 不带密码」。
 *
 * **两轮试**：第一轮按扫描结果选（读到明确的 WPA2 就带密码，读到 OPEN 或没扫到就无密码），
 * 第一轮连不上就用配置的密码再试一轮。
 *
 * 第二轮覆盖的是「第一轮那次扫描恰好失败」的情况 —— 板子刚起 AP 还没发信标、
 * 射频被占、扫描被 `ESP_ERR_WIFI_STATE` 挡掉。这时第一轮会挑成「无密码」，
 * 第二轮用配置里的密码再试一次。
 *
 * 它**修不了**「AP 的 RSN IE 读不出来」的情况：带密码时 ESP-IDF 会把扫描阈值
 * 强制改回 `WIFI_AUTH_WPA2_PSK`（见上面那条 `authmode threshold changes` 日志），
 * 读作 `OPEN` 的 AP 在扫描阶段就被过滤掉，照样连不上 —— 那是板子侧 beacon
 * 的问题，只能等驱动修。
 *
 * @param attempt 第几轮（0 = 首轮，1 = 改用配置的密码重试）
 * @return true 配置已写入且连接已发起
 */
static bool sta_apply_preset(const char *ssid, const char *password, int attempt)
{
    bool use_password = (password != NULL && password[0] != '\0');

    if (attempt == 0) {
        wifi_auth_mode_t target_mode = WIFI_AUTH_UNKNOWN;

        static wifi_ap_record_t recs[SCAN_CHAN_LOOKUP_MAX];
        int n = wifi_prov_scan(recs, SCAN_CHAN_LOOKUP_MAX);
        for (int i = 0; i < n; i++) {
            if (strcmp((const char *)recs[i].ssid, ssid) == 0) {
                target_mode = recs[i].authmode;
                ESP_LOGI(TAG, "目标 AP \"%s\" 宣告加密方式 %s", ssid, authmode_text(target_mode));
                break;
            }
        }

        switch (target_mode) {
        case WIFI_AUTH_WPA_PSK:
        case WIFI_AUTH_WPA2_PSK:
        case WIFI_AUTH_WPA_WPA2_PSK:
        case WIFI_AUTH_WPA3_PSK:
        case WIFI_AUTH_WPA2_WPA3_PSK:
            /* AP 明确宣告是加密的，带密码连 */
            break;
        case WIFI_AUTH_OPEN:
            ESP_LOGW(TAG, "目标 AP \"%s\" 读作开放网络，先按无密码方式关联", ssid);
            use_password = false;
            break;
        default:
            ESP_LOGW(TAG, "扫描没找到目标 AP \"%s\"，先按无密码方式试一次", ssid);
            use_password = false;
            break;
        }
    } else {
        /* 第二轮：一律用配置的密码 */
        ESP_LOGW(TAG, "改用配置的密码再试一次关联");
    }

    if (!sta_apply(ssid, use_password ? password : NULL)) {
        return false;
    }
    sta_connect();
    return true;
}

/* ------------------------------------------------------------------ */
/* BLE 配网（官方 protocomm）                                            */
/* ------------------------------------------------------------------ */

/**
 * 启动官方 protocomm BLE 配网服务。
 *
 * 这里用 ESP_ERROR_CHECK：启动失败属于初始化级错误，设备带着半个功能继续跑更难定位，
 * 不如直接复位重来。备用热点那条路径不经过这里，正是因为风险不值当。
 */
static void ble_prov_start(void)
{
    network_prov_mgr_config_t cfg = {
        .scheme = network_prov_scheme_ble,
        .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM,
    };
    ESP_ERROR_CHECK(network_prov_mgr_init(cfg));
    ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(
        NETWORK_PROV_SECURITY_1, NULL, PROV_SERVICE_NAME, PROV_SERVICE_KEY));
    s_ble_prov_running = true;
    ESP_LOGI(TAG, "BLE 配网服务已启动（Espressif App / ESP BLE Provisioning）");
}

/**
 * 停止并反初始化 BLE 配网服务。
 *
 * 配网成功后调用，顺便把蓝牙资源释放掉。
 */
static void ble_prov_stop(void)
{
    if (!s_ble_prov_running) {
        return;
    }
    network_prov_mgr_deinit();
    s_ble_prov_running = false;
    ESP_LOGI(TAG, "BLE 配网服务已停止");
}

/* 配网成功后延迟关闭 SoftAP 的延时：让手机还能看到"连接成功"页面 */
#define AP_CLOSE_DELAY_MS  8000

/**
 * 延时关闭 SoftAP 后退出。
 *
 * 配网成功后不能立刻关热点，否则手机上还没显示出成功页面就被断网了。
 */
static void ap_close_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(AP_CLOSE_DELAY_MS));
    ap_stop();
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* 配网模式切换                                                        */
/* ------------------------------------------------------------------ */

/**
 * 收掉配网用的 SoftAP，把射频整个让给 STA。
 *
 * ESP32 经典款只有一颗射频，SoftAP 与 STA 不能同时工作：
 * 目标 AP 在别的信道时射频在两个信道之间来回跳，STA 的 DHCP 收不到应答；
 * 同信道时 AP 的持续发射也会挤掉 STA 的接收。两种情况的表现都一样 ——
 * 关联成功（assoc -> run）却拿不到 IP，随后被 IP 丢失事件打断连接，
 * 陷入「连上 → 拿不到 IP → 热点不关 → 再也拿不到 IP」的死循环。
 *
 * 所以用户提交凭据之后必须把热点收掉。
 */
static void prov_stop_ap(void)
{
    if (s_fallback_ap) {
        fallback_ap_stop();
        return;
    }
    if (s_provisioning) {
        s_provisioning = false;
        ble_prov_stop();
        captive_dns_stop();
        ap_stop();
        ESP_LOGI(TAG, "配网热点已关闭，射频让给 STA");
    }
}

/**
 * 进入配网模式：开 SoftAP 热点 + 启动 BLE 配网服务。
 *
 * captive DNS 一并启动，手机连上热点后任意域名探测都会被引到配网页。
 */
static void enter_provisioning_mode(void)
{
    if (s_provisioning) {
        return;
    }
    s_provisioning = true;
    s_retry_count = 0;

    /* 顺序很关键：官方 BLE scheme 的 wifi_mode 硬编码为 WIFI_MODE_STA，
     * 启动它会把 WiFi 模式改成 STA 从而关掉 AP。所以先起 BLE，再开 AP 改回 APSTA。
     * 本地模式不启 BLE：用户根本没打算联网，这条路走不通。 */
    if (!s_local_mode) {
        ble_prov_start();
    }
    if (!ap_start(PROV_AP_CHANNEL)) {
        ESP_LOGE(TAG, "配网热点开启失败");
    }
    captive_dns_start();
    dhcp_set_dns_to_ap();

    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    ESP_LOGI(TAG, "配网模式已就绪，当前 WiFi 模式 = %s",
             mode == WIFI_MODE_APSTA ? "APSTA" : mode == WIFI_MODE_AP ? "AP" : "其它");
    ESP_LOGI(TAG, "手机可选择：① 连热点 %s 后浏览器打开 %s；② 用 Espressif App 走 BLE",
             PROV_AP_SSID, WIFI_PROV_AP_IP);
}

/* ------------------------------------------------------------------ */
/* 重连任务                                                            */
/* ------------------------------------------------------------------ */

/** 算出下一次重连该等多久。
 *
 *  两段式：前 3 次按 1→2→4 秒快速试（覆盖路由器瞬断），之后固定 60 秒一次，
 *  把射频完整让给热点，用户才能安稳连上热点去选使用方式。
 *
 * @return 本次重连前要等的毫秒数 */
static int retry_delay_ms(void)
{
    if (s_retry_count <= 0) {
        return RETRY_MIN_MS;
    }
    if (s_retry_count <= RETRY_FAST_STEPS) {
        return RETRY_MIN_MS << (s_retry_count - 1);   /* 1、2、4 秒 */
    }
    return RETRY_STEADY_MS;
}

/* 独立任务做退避重连：绝不在事件回调里阻塞，否则会卡住整个事件循环。
 *
 * 关键点：无论是否处于配网模式都要重连。路由器恢复后设备必须能自动切回 STA，
 * 否则会一直卡在配网模式里再也上不了网。 */
static void retry_task(void *arg)
{
    uint32_t next_try = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(RETRY_POLL_MS));
        uint32_t now = now_ms();

        if (s_connected) {
            s_retry_count = 0;
            next_try = 0;
            continue;
        }

        /* 本地模式：用户明确不要联网，不做任何重连尝试 */
        if (s_local_mode) {
            continue;
        }

        /* 预置直连的配置还没就位时不重连：esp_wifi 里此刻还是空的，
           连了也没目标，而且 STA 会一直占在「连接中」，
           挡住 preset_connect_task 的 set_config。 */
        if (s_preset_ssid[0] != '\0' && !s_preset_ready) {
            continue;
        }

        if (!wifi_prov_is_provisioned()) {
            continue;   /* 还没配过网，等用户填完凭据 */
        }

        if (s_switching) {
            continue;   /* 正在切换网络，重连任务避让，别抢跑 */
        }

        /* 附近 AP 诊断在扫的时候，STA 完全休息：单射频，扫描期间没法关联，
           边扫边连等于两边都成不了。诊断扫完（或扫到目标）再恢复重连。 */
        if (s_scan_diag_running) {
            continue;
        }

        /* 断网太久（多半是密码变了或路由器改名）→ 开备用热点让用户能重新填，
           但重连不停止。宽限期从「本次断网开始」算起，重试失败不再重置它。
           STA 已经关联上就说明网络回来了，别去打断它。
           让路窗口内不开热点：那段时间热点是关着的，STA 正需要独占射频。

           预置直连模式**不开**备用热点：凭据写在固件里，不存在「用户得重新填」
           这回事，开热点只有一个作用 —— 跟 STA 抢那颗射频，把重连彻底拖死
           （实测掉线后十几分钟连不回来）。这个模式下让射频完全归 STA。 */
        if (s_preset_ssid[0] == '\0' &&
            !s_fallback_ap && !s_provisioning &&
            s_disconnected_at != 0 && now - s_disconnected_at >= FALLBACK_AP_GRACE_MS &&
            now >= s_ap_yield_until &&
            !sta_is_associated()) {
            fallback_ap_start();
        }

        /* 有连接尝试要立刻发起时不等退避 */
        if (s_force_try) {
            s_force_try = false;
            next_try = 0;
        }

        if (now < next_try) {
            continue;
        }
        int delay = retry_delay_ms();
        /* 让路窗口短，退避也得跟着压下来，不然窗口过期一次都没试完 */
        if (now < s_ap_yield_until && delay > YIELD_RETRY_MAX_MS) {
            delay = YIELD_RETRY_MAX_MS;
        }
        next_try = now + delay;

        sta_connect();
    }
}

/* ------------------------------------------------------------------ */
/* 事件处理                                                             */
/* ------------------------------------------------------------------ */

/**
 * 处理 WiFi 与 IP 层事件。
 *
 * 回调跑在事件循环任务里，不能阻塞；所有耗时动作（延时关闭热点、切换网络）
 * 都交给各自的任务去做，否则会卡住整个事件循环。
 */
static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_preset_ssid[0] != '\0') {
            /* 预置直连：等 STA 接口就绪后由 preset_connect_task 接手 */
            if (!s_preset_connect_started) {
                s_preset_connect_started = true;
                if (xTaskCreate(preset_connect_task, "preset_conn", 4096,
                                NULL, 5, NULL) != pdPASS) {
                    /* 任务没起来就不能一直占着「预置配置未就位」——
                       那样后台重连永远避让，设备彻底失联。 */
                    s_preset_connect_started = false;
                    s_preset_ready = true;
                    ESP_LOGE(TAG, "预置连接任务创建失败，退回后台重连");
                }
            }
        } else {
            sta_start_connect();
        }

    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
        s_connected = false;
        /* 只在本次断网的第一次打时间戳：重试失败会反复触发断开事件，
           若每次都刷新，备用热点的宽限期永远走不满。 */
        if (s_disconnected_at == 0) {
            s_disconnected_at = now_ms();
        }
        s_retry_count++;
        s_last_reason = e ? e->reason : 0;
        if (s_on_state) {
            s_on_state(false, s_on_state_ctx);
        }
        ESP_LOGW(TAG, "WiFi 断开 (reason=%d: %s)，第 %d 次失败，退避重连中",
                 e ? e->reason : -1, wifi_prov_reason_text(e ? e->reason : 0),
                 s_retry_count);

        /* 不在这里转配网模式、也不阻止重连：断网是常态，路由器随时可能回来。
           重连由 retry_task 负责，退避到 30 秒一次，一直试下去。 */

        /* 连不上时把周围 AP 打出来：reason code 只说「没找到」，得知道空口上
           到底有什么才能定位是「没看到」还是「看到了连不上」。
           延后到第 3 次失败才启动：前几次是纯 STA 关联，诊断扫描会跟它抢射频，
           反而把本该成功的关联搅黄。
           只在预置直连模式下开：纯配网模式下没有「目标 SSID」可比对，
           这个任务会白跑满全程（见 scan_diag_task 里的说明）。 */
        if (s_preset_ssid[0] != '\0' && !s_scan_diag_running &&
            !s_scan_diag_done && s_retry_count >= SCAN_DIAG_AFTER_FAILS) {
            s_scan_diag_running = true;
            if (xTaskCreate(scan_diag_task, "scan_diag", 4096, NULL, 4, NULL) != pdPASS) {
                s_scan_diag_running = false;
            }
        }

        /* 预置直连的「换一种加密方式重试」由 preset_connect_task 自己串行完成
           （它会等本轮的结果再决定要不要换方式），这里不再另起任务 ——
           两个任务并发会互相顶掉 esp_wifi 里的配置。 */

    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "有设备连上配网热点");

    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(TAG, "有设备离开配网热点");

    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        /* 本地模式本来就不联网，IP 掉了是预期内的。
           这里必须直接返回：热点是用户唯一的入口，收掉它手机当场掉线；
           s_on_state(false) 还会把仪表盘换成配网页，把用户正在做的事打断。 */
        if (s_local_mode) {
            ESP_LOGD(TAG, "本地模式下 IP 丢失（预期内），保持热点不变");
            s_connected = false;
            return;
        }

        /* 链路可能还在，但 DHCP 租约没了。主动断开一次，让重连流程重新走一遍。 */
        s_connected = false;
        if (s_disconnected_at == 0) {
            s_disconnected_at = now_ms();
        }
        ESP_LOGW(TAG, "IP 丢失，准备重新连接路由器");
        if (s_on_state) {
            s_on_state(false, s_on_state_ctx);
        }

        /* 备用热点开着时，STA 的 DHCP 收不到应答（单射频，AP 发射挤掉 STA 接收），
           于是「关联成功但拿不到 IP」。把热点收掉，留一段让路窗口专供 STA，
           窗口里连上就恢复联网；窗口到期还没连上，retry_task 会把热点开回来。
           注意窗口必须存在：没有它，热点关掉一秒就被重开，STA 永远抢不到
           一段完整的无干扰时间，设备会卡在热点里再也切不回路由器。 */
        if (s_fallback_ap) {
            ESP_LOGW(TAG, "收掉备用热点，让路 %d ms 给 STA，否则拿不到 IP",
                     FALLBACK_STA_YIELD_MS);
            fallback_ap_stop();
            s_ap_yield_until = now_ms() + FALLBACK_STA_YIELD_MS;
            s_force_try = true;
        }
        esp_wifi_disconnect();

    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        /* 本地模式不该有 IP：切模式那一刻可能刚连上旧路由器，
           留着就等于用户选了「不联网」设备却在偷偷联网。立刻断开。 */
        if (s_local_mode) {
            ESP_LOGW(TAG, "本地模式下拿到 IP，断开连接");
            esp_wifi_disconnect();
            return;
        }

        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        ESP_LOGI(TAG, "已连接路由器，IP: %s", s_ip);
        s_connected = true;
        s_disconnected_at = 0;
        s_retry_count = 0;
        s_scan_diag_done = false;   /* 连上了，下一次掉线还能再诊断一轮 */
        s_switching = false;     /* 切换成功，重连任务恢复常态 */
        s_ap_yield_until = 0;    /* 已经连上了，让路窗口没必要留着 */
        s_force_try = false;

        /* 新网络真的连上了，才把它作为长期凭据存进 NVS */
        if (s_pending_ssid[0] != '\0') {
            ESP_LOGI(TAG, "新网络连上，保存凭据: %s", s_pending_ssid);
            creds_save(s_pending_ssid, s_pending_password);
            s_pending_ssid[0] = '\0';
        }

        /* 配网完成：收摊。SoftAP 延迟关闭，让手机有机会看到成功页。 */
        if (s_provisioning) {
            s_provisioning = false;
            ble_prov_stop();
            captive_dns_stop();
            xTaskCreate(ap_close_task, "ap_close", 3072, NULL, 5, NULL);
        }

        /* 备用热点收摊：路由器回来了就没必要再开着 */
        fallback_ap_stop();
        if (s_on_state) {
            s_on_state(true, s_on_state_ctx);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 切换 WiFi                                                          */
/* ------------------------------------------------------------------ */

/* 新网络给这么长时间还没连上，就回滚回原来的网络 */
#define SWITCH_ROLLBACK_MS  20000

typedef struct {
    char ssid[33];
    char password[64];
} switch_args_t;

/** 断开当前连接，改连指定网络 */
static void sta_reconnect_to(const char *ssid, const char *password)
{
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    /* sta_apply 只写配置不发连接，这里必须显式发起 ——
       切换期间后台重连是避让的（s_switching），没人替我们连。 */
    if (sta_apply(ssid, password)) {
        sta_connect();
    }
}

/**
 * 切换看门狗：新网络在这段时间内没连上（密码打错、路由器不在范围），
 * 就把 STA 配置改回 NVS 里原来的凭据，设备自动回原网络，不至于失联。
 *
 * NVS 里没有旧凭据时无处可退，只清掉待生效的凭据，等待用户重新填。
 */
static void rollback_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(SWITCH_ROLLBACK_MS));

    if (s_pending_ssid[0] == '\0') {
        vTaskDelete(NULL);     /* 已经连上了，凭据在 GOT_IP 里存好了 */
        return;
    }

    creds_t old;
    if (creds_load(&old) == ESP_OK && old.ssid[0] != '\0') {
        ESP_LOGW(TAG, "新网络 %s 连不上，回滚到原网络 %s", s_pending_ssid, old.ssid);
        sta_reconnect_to(old.ssid, old.password);
    } else {
        /* 从来没配过网（首次配网失败），旧网络不存在，无处可退。
           必须把配网热点重新开回来，否则用户再也进不去配网页面。 */
        ESP_LOGE(TAG, "新网络 %s 连不上且没有旧网络可退，重新开启配网热点", s_pending_ssid);
        enter_provisioning_mode();
    }
    s_pending_ssid[0] = '\0';
    s_switching = false;

    vTaskDelete(NULL);
}

/**
 * 切换到新网络：先等 1.5 秒让调用方的 HTTP 响应发出去，再断开当前连接改连新网络。
 * 断开与改配置之间留 300 ms，避开重连任务抢跑连回旧网络。
 *
 * 收掉配网热点也在这一步做：SoftAP 与 STA 共用一颗射频，
 * 热点开着时连上去多半拿不到 IP（见 prov_stop_ap 的说明）。
 *
 * 参数里的 switch_args_t 由本任务负责释放。
 */
static void switch_task(void *arg)
{
    switch_args_t *a = (switch_args_t *)arg;

    vTaskDelay(pdMS_TO_TICKS(1500));

    ESP_LOGI(TAG, "切换 WiFi：断开当前连接，改连 %s", a->ssid);

    /* 先把射频让给 STA，再连新网络 */
    prov_stop_ap();
    sta_reconnect_to(a->ssid, a->password);

    xTaskCreate(rollback_task, "wifi_rollback", 3072, NULL, 5, NULL);

    free(a);
    vTaskDelete(NULL);
}

/**
 * 延时断开 WiFi 并回到配网模式。
 *
 * 延时 1.5 秒是给网页的 HTTP 响应留出发送时间 ——
 * 断开之后手机立刻就访问不到设备了。
 */
static void disconnect_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));

    ESP_LOGI(TAG, "断开当前 WiFi 连接，清除凭据，回到配网模式");

    /* 先清凭据再断开：重连任务每秒检查一次「还有没有凭据」，
       反过来的话，中间那一瞬它可能又把连上了。 */
    wifi_prov_clear_credentials();
    esp_wifi_disconnect();
    enter_provisioning_mode();

    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

/**
 * 初始化 WiFi 协议栈，并按已有凭据决定是直接连接还是进入配网模式。
 *
 * 有凭据就以 STA 模式连接；没凭据就同时开 SoftAP 配网页面与 BLE 配网服务。
 * 连接失败由独立任务做退避重连，连上后关闭 SoftAP 并停止 BLE 服务。
 *
 * @param cb   连接状态变化回调，可为 NULL
 * @param ctx  回调上下文
 */
esp_err_t wifi_prov_start(wifi_prov_state_cb_t cb, void *ctx,
                           const char *preset_ap_ssid, const char *preset_ap_password)
{
    s_on_state = cb;
    s_on_state_ctx = ctx;

    /* 板子 AP 的预置凭据：不写 NVS，只在内存里用 */
    s_preset_ssid[0] = '\0';
    s_preset_password[0] = '\0';
    if (preset_ap_ssid != NULL) {
        strncpy(s_preset_ssid, preset_ap_ssid, sizeof(s_preset_ssid) - 1);
    }
    if (preset_ap_password != NULL) {
        strncpy(s_preset_password, preset_ap_password, sizeof(s_preset_password) - 1);
    }

    /* NVS */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    /* 栈给到 4KB：重连任务里会走 fallback_ap_start → 找信道 → 扫描这条链 */
    xTaskCreate(retry_task, "wifi_retry", 4096, NULL, 5, NULL);

    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    /* 热点地址要在开热点之前定下来，否则 DHCP 先按默认地址发过一轮 */
    ap_set_static_ip();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_LOST_IP, &on_wifi_event, NULL, NULL));

    /* 判断是否已有凭据：先读自己的 NVS，再回退到 esp_wifi 保存的配置。
     * 本地模式优先：用户选了「不联网」，连凭据都不去碰。 */
    creds_t c;
    wifi_config_t sta_cfg = { 0 };
    bool have_creds = false;

    s_local_mode = local_flag_load();

    /* 有预置的板子 AP 凭据时**不读** NVS 里的旧凭据：预置的优先级更高，
       设备是终端的专属终端，不该被「上次配过别的网络」挡住。 */
    if (!s_local_mode && s_preset_ssid[0] == '\0') {
        if (creds_load(&c) == ESP_OK && c.ssid[0] != '\0') {
            sta_apply(c.ssid, c.password);
            have_creds = true;
        } else if (esp_wifi_get_config(WIFI_IF_STA, &sta_cfg) == ESP_OK && sta_cfg.sta.ssid[0] != '\0') {
            /* 可能是通过官方 BLE 配网存的（esp_wifi 自己落的 NVS），收编到我们的存储 */
            creds_save((const char *)sta_cfg.sta.ssid, (const char *)sta_cfg.sta.password);
            sta_start_connect();
            have_creds = true;
        }
    }

    /* 预置直连模式：先把 esp_wifi 里遗留的旧 STA 配置清掉。
       **必须在 STA 接口启用之前** —— 一旦 esp_wifi_set_mode(WIFI_MODE_STA)，
       驱动会拿 esp_wifi NVS 里存的旧配置自动发起连接，STA 立刻占在「连接中」，
       之后所有 set_config 都撞上 ESP_ERR_WIFI_STATE
       （那个错误的意思就是「WiFi still connecting」）。
       这个时机（WiFi 还没 start、mode 还是 NULL）set_config 是允许的 ——
       纯配网路径下面的 sta_apply() 也是这么写的。

       清不掉不致命：出厂固件的 NVS 本来就是空的，清理只是为了兼容
       「设备上存过别的路由器凭据」的情况。 */
    if (!s_local_mode && s_preset_ssid[0] != '\0') {
        wifi_config_t empty = { 0 };
        esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &empty);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "清理旧的 STA 配置失败（不影响预置直连）: %s",
                     esp_err_to_name(err));
        }
    }

    ESP_ERROR_CHECK(esp_wifi_start());

    if (s_local_mode) {
        /* 本地模式：只开热点，不连任何路由器。
           用 APSTA 而不是纯 AP —— STA 接口得留着，否则切回联网时
           esp_wifi_scan_start 会失败（纯 AP 模式没有 STA 接口，扫描无从发起）。
           STA 侧不连接靠 s_local_mode 拦住 sta_start_connect 与 retry_task。 */
        ESP_LOGI(TAG, "本地模式：只开热点 %s（%s），不连接任何路由器",
                 PROV_AP_SSID, WIFI_PROV_AP_IP);
        s_provisioning = true;
        if (!ap_start(PROV_AP_CHANNEL)) {
            ESP_LOGE(TAG, "本地模式的热点开启失败");
        }
        captive_dns_start();
        dhcp_set_dns_to_ap();
    } else if (s_preset_ssid[0] != '\0') {
        /* 预置的板子 AP 凭据**优先于** NVS 里保存的旧凭据：
           出厂固件连的就是板子，不该被「上次配过别的网络」挡住。
           这条优先级是产品形态决定的 —— 设备是终端的专属终端，不是通用 WiFi 设备。

           这里只把 STA 模式打开 —— 扫描与实际连接由 STA_START 事件触发的
           preset_connect_task 接手（那时射频才真正就绪）。 */
        ESP_LOGI(TAG, "使用预置板子 AP 凭据: %s", s_preset_ssid);
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    } else if (!have_creds) {
        enter_provisioning_mode();
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_LOGI(TAG, "已有凭据，尝试连接路由器");
    }

    return ESP_OK;
}

/** 当前是否已连上路由器并拿到 IP。 */
bool wifi_prov_is_connected(void)
{
    return s_connected;
}

/**
 * 当前是否处于配网模式（热点开着，用户可用 WIFI_PROV_AP_IP 访问设备）。
 *
 * 对外含义是「热点开着」，所以断网回退时开的备用热点也算在内。
 */
bool wifi_prov_is_provisioning(void)
{
    return s_provisioning || s_fallback_ap;
}

/**
 * 当前是否处于本地模式（只开热点，不连路由器）。
 */
bool wifi_prov_is_local_mode(void)
{
    return s_local_mode;
}

/**
 * 切到本地模式的任务体。
 *
 * 延时 1.5 秒是给网页的 HTTP 响应留出发送时间 ——
 * 之后设备会切到纯 AP 模式，手机随即就与设备的 STA 侧失联。
 */
static void local_mode_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));

    ESP_LOGI(TAG, "切到本地模式：断开路由器，热点常驻，不再重连");

    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));

    /* 热点必须开着 —— 用户就是靠它访问设备的。
       从联网状态切过来时热点还没开，这里补开。
       ap_start() 设的是 APSTA：STA 接口留着给切回联网时扫描用，
       连接靠 s_local_mode 拦住，不会真的去连路由器。 */
    if (!s_provisioning && !s_fallback_ap) {
        bool ok = ap_start(PROV_AP_CHANNEL);
        if (!ok) {
            /* 驱动可能还在退出「连接中」状态，隔一会儿再试一次 */
            vTaskDelay(pdMS_TO_TICKS(500));
            ok = ap_start(PROV_AP_CHANNEL);
        }
        if (ok) {
            captive_dns_start();
            dhcp_set_dns_to_ap();
            s_provisioning = true;
        } else {
            ESP_LOGE(TAG, "本地模式的热点开启失败，设备没有可访问地址");
        }
    }

    s_connected = false;
    s_disconnected_at = 0;
    s_retry_count = 0;

    /* 本地模式的热点是「常驻热点」，不是「断网备用热点」。
       两者语义必须分开：备用热点开着时 STA 拿不到 IP 会触发让路、收掉热点，
       本地模式不需要让路 —— 收掉热点等于把用户唯一的入口也关了，手机当场掉线。 */
    s_fallback_ap = false;
    s_provisioning = true;

    if (s_on_state) {
        s_on_state(false, s_on_state_ctx);
    }

    ESP_LOGI(TAG, "已进入本地模式，访问 %s 即可控制设备", WIFI_PROV_AP_IP);

    vTaskDelete(NULL);
}

/**
 * 切到本地模式：不连路由器，只开热点。
 *
 * 延时执行（1.5 秒），给网页的 HTTP 响应先发出去。
 */
esp_err_t wifi_prov_enable_local_mode(void)
{
    /* 标志先置位：重连任务与 STA_START 事件从这一刻起就不再碰路由器了 */
    s_local_mode = true;
    local_flag_save(true);

    if (xTaskCreate(local_mode_task, "wifi_local", 3072, NULL, 5, NULL) == pdPASS) {
        return ESP_OK;
    }
    ESP_LOGE(TAG, "本地模式切换任务创建失败");
    s_local_mode = false;
    local_flag_save(false);
    return ESP_FAIL;
}

/**
 * 取当前用户能访问的 IP 地址。
 *
 * STA 没连上但备用热点开着时，返回的是 SoftAP 的地址；否则返回 STA 拿到的地址，
 * 未连接时为 "0.0.0.0"。返回内部缓冲，调用方不要释放。
 */
const char *wifi_prov_get_ip(void)
{
    if (!s_connected && (s_fallback_ap || s_local_mode)) {
        return CAPTIVE_DNS_AP_IP;
    }
    if (!s_connected) {
        /* 断网中且还没开热点：此刻没有任何可访问地址。s_ip 里还留着上次
           拿到的旧地址，直接返回会让人以为设备还能从那个 IP 访问。 */
        return "0.0.0.0";
    }
    return s_ip;
}

/** 取最后一次断开的原因码（esp_wifi 的 reason），从未断开过则返回 0。 */
int wifi_prov_get_last_reason(void)
{
    return s_last_reason;
}

/**
 * 把 esp_wifi 的断开原因码翻译成中文说明。
 *
 * @param reason esp_wifi 的 reason 值
 * @return 常量字符串，调用方不要释放
 */
const char *wifi_prov_reason_text(int reason)
{
    /* 码值取自 IDF v6 的 wifi_event_sta_disconnect_reason_t
       （旧版 IDF 的编号与此不同，别照抄老表） */
    switch (reason) {
    case 1:   return "未指定原因";
    case 2:   return "认证过期（与路由器的认证会话失效）";
    case 3:   return "认证期间被断开";
    case 4:   return "长时间无通信，被解除关联";
    case 8:   return "离开导致的解除关联";
    case 14:  return "MIC 校验失败";
    case 15:  return "四次握手超时（通常是密码错误）";
    case 23:  return "802.1X 认证失败（密码错误）";
    case 36:  return "设备主动离开";
    case 39:  return "超时";
    case 46:  return "路由器主动断开";
    case 47:  return "AP 主动断开";
    case 200: return "信标超时（路由器可能已关机或不在范围内）";
    case 201: return "找不到该网络（SSID 不存在或不在范围内）";
    case 202: return "认证失败（密码错误）";
    case 203: return "关联失败";
    case 204: return "握手超时";
    case 205: return "连接失败";
    case 206: return "路由器时序复位";
    case 207: return "漫游";
    default:  return "未知原因";
    }
}

/* 扫描：只扫一轮。
 *
 * ESP32 经典款只有一颗射频，AP 与 STA 共用 —— 扫描时射频要逐信道跳，
 * SoftAP 就发不出信标了。连着配网热点的手机/电脑判定 AP 失联就会掉线，
 * 实测连扫 3 轮（信标空白 6~8 秒）必掉。
 * 所以这里只扫一轮（信标空白约 2 秒），结果由调用方累积，
 * 反复刷新可以把列表补全。 */
#define SCAN_SHOW_HIDDEN  0   /* 隐藏网络连不上（名字都不知道），不扫，省时间 */

/**
 * 判断某个 BSSID 是否已经出现在结果列表里。
 *
 * 同一张热点可能被扫到多次（信号、频段不同），按 BSSID 去重才能给用户一份干净的列表。
 */
static bool bssid_seen(const wifi_ap_record_t *list, int n, const uint8_t *bssid)
{
    for (int i = 0; i < n; i++) {
        if (memcmp(list[i].bssid, bssid, 6) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * 按 RSSI 降序排序（信号强的排前面）。
 *
 * 插入排序：列表长度是几十级别，O(n²) 完全够用，不必引第三方库。
 */
void wifi_prov_sort_by_rssi(wifi_ap_record_t *list, int n)
{
    for (int i = 1; i < n; i++) {
        wifi_ap_record_t key = list[i];
        int j = i - 1;
        while (j >= 0 && list[j].rssi < key.rssi) {
            list[j + 1] = list[j];
            j--;
        }
        list[j + 1] = key;
    }
}

/**
 * 扫描周围 WiFi 热点。
 *
 * 一次只扫一轮：ESP32 经典款只有一颗射频，AP 与 STA 共用，扫描期间 SoftAP 发不出信标，
 * 连着热点的客户端会判定 AP 失联而掉线，所以靠调用方反复刷新来累积补全列表。
 *
 * @param out  结果数组
 * @param max  数组长度
 * @return 找到的热点数；参数非法或扫描启动失败返回 -1
 */
int wifi_prov_scan(wifi_ap_record_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return -1;
    }

    int total = 0;

    wifi_scan_config_t scan_cfg = {
        .show_hidden = SCAN_SHOW_HIDDEN,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = {
            .active = { .min = 0, .max = 50 },
            .passive = 120,
        },
        /* 每扫完一个信道就回主信道（= SoftAP 的信道）停 150ms，
           让 SoftAP 把信标补上 —— 否则连着热点的客户端会判定 AP 失联而掉线。
           默认值 30ms 不够，补不满一个信标间隔（100ms）。 */
        .home_chan_dwell_time = 150,
        .coex_background_scan = true,   /* AP+STA 共存时按共存规则扫描 */
    };

    uint32_t t0 = now_ms();
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);   /* 阻塞式 */
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "扫描启动失败: %s", esp_err_to_name(err));
        return -1;
    }
    uint32_t cost = now_ms() - t0;

    uint16_t found = 0;
    if (esp_wifi_scan_get_ap_num(&found) == ESP_OK && found > 0) {
        /* 结果先读到临时区，再按 BSSID 去重 */
        wifi_ap_record_t *tmp = malloc(found * sizeof(wifi_ap_record_t));
        if (tmp != NULL) {
            uint16_t got = found;
            if (esp_wifi_scan_get_ap_records(&got, tmp) == ESP_OK) {
                for (uint16_t i = 0; i < got && total < max; i++) {
                    if (!bssid_seen(out, total, tmp[i].bssid)) {
                        out[total++] = tmp[i];
                    }
                }
            }
            free(tmp);
        }
    }

    ESP_LOGI(TAG, "扫描完成：%d 个热点，耗时 %u ms（这期间 SoftAP 无法发信标）",
             total, (unsigned)cost);
    if (total == 0) {
        return 0;
    }
    wifi_prov_sort_by_rssi(out, total);
    return total;
}

/**
 * 是否已有可用凭据。
 *
 * 待生效的新凭据也算数 —— 用户刚填完还没连上时，重连任务仍应认为「已配网」，
 * 否则会一直停在等凭据的状态。
 */
bool wifi_prov_is_provisioned(void)
{
    if (s_pending_ssid[0] != '\0') {
        return true;    /* 有待生效的凭据，视为已配网 */
    }
    creds_t c;
    if (creds_load(&c) == ESP_OK && c.ssid[0] != '\0') {
        return true;
    }
    wifi_config_t cfg = { 0 };
    return esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK && cfg.sta.ssid[0] != '\0';
}

/**
 * 清掉已保存的 WiFi 凭据。
 *
 * 用于「恢复出厂设置」：清掉之后设备下次启动没有凭据可读，会重新进配网模式。
 *
 * 必须连 esp_wifi 自己那份 STA 配置一起清 —— 它也往 flash 里存了一份，
 * 不清的话 wifi_prov_start() 会把它当成「官方 BLE 配网存的」收编回来，
 * 设备照样连上旧网络，等于没清。
 *
 * 调用后当前连接会断掉，调用方一般紧接着就重启设备。
 */
esp_err_t wifi_prov_clear_credentials(void)
{
    /* 本地模式标志一起清：连都不连了，留着「本地模式」标记没有意义，
       恢复出厂后设备应该回到未配网状态。 */
    s_local_mode = false;
    local_flag_save(false);

    nvs_handle_t h;
    esp_err_t err = nvs_open(CREDS_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_erase_key(h, CREDS_NVS_KEY);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "已清除 WiFi 凭据");
    } else {
        ESP_LOGW(TAG, "打开 NVS %s 失败: %s", CREDS_NVS_NAMESPACE, esp_err_to_name(err));
    }

    esp_err_t r = esp_wifi_restore();
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "恢复 esp_wifi 默认配置失败: %s", esp_err_to_name(r));
    }

    return err;
}

/**
 * 取已保存的 WiFi 凭据。
 *
 * 设备自己存的密码是明文（NVS blob），这里原样取出。
 * 用来在配网页里显示「连的是哪个网络、密码是什么」——
 * 用户点已连接的那个网络时要看的就是这个。
 *
 * @param ssid          SSID 输出缓冲，可为 NULL
 * @param ssid_size     SSID 缓冲长度
 * @param password      密码输出缓冲，可为 NULL
 * @param password_size 密码缓冲长度
 * @return true 表示取到了
 */
bool wifi_prov_get_credentials(char *ssid, size_t ssid_size,
                               char *password, size_t password_size)
{
    creds_t c;
    bool ok = false;

    if (creds_load(&c) == ESP_OK && c.ssid[0] != '\0') {
        ok = true;
    } else {
        /* 可能是官方 BLE 配网存的 —— 那份在 esp_wifi 自己的配置里 */
        wifi_config_t cfg = { 0 };
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK && cfg.sta.ssid[0] != '\0') {
            memset(&c, 0, sizeof(c));
            strncpy(c.ssid, (const char *)cfg.sta.ssid, sizeof(c.ssid) - 1);
            strncpy(c.password, (const char *)cfg.sta.password, sizeof(c.password) - 1);
            ok = true;
        }
    }

    if (!ok) {
        return false;
    }

    if (ssid != NULL && ssid_size > 0) {
        strncpy(ssid, c.ssid, ssid_size - 1);
        ssid[ssid_size - 1] = '\0';
    }
    if (password != NULL && password_size > 0) {
        strncpy(password, c.password, password_size - 1);
        password[password_size - 1] = '\0';
    }
    return true;
}

/**
 * 断开当前 WiFi 连接，设备回到配网模式。
 *
 * **必须连已保存的凭据一起清掉**：不清的话重连任务会按退避策略把你又连回去
 * （最长 30 秒一次），「断开」等于没断。
 * 代价是设备之后没有网络可用 —— 要用手机连它的热点重新配网。
 *
 * 断开是延时执行的：调用方的 HTTP 响应必须先发出去，
 * 因为手机随即就失去与设备的连接。
 *
 * @return ESP_OK 表示已安排断开
 */
esp_err_t wifi_prov_disconnect(void)
{
    if (xTaskCreate(disconnect_task, "wifi_disc", 3072, NULL, 5, NULL) == pdPASS) {
        return ESP_OK;
    }
    ESP_LOGE(TAG, "断开任务创建失败");
    return ESP_FAIL;
}

/**
 * 提交新的 WiFi 凭据。
 *
 * 凭据先放内存里当「待生效」，真的连上才写进 NVS；密码打错不会覆盖原来能用的凭据。
 * 只要当前连着别的网络、或者配网热点开着，就走延时切换：
 * 先等 1.5 秒让网页的 HTTP 响应发出去，再收掉热点、断开、改连新网络。
 * 20 秒内没连上自动回滚回原网络；从来没配过网时无处可退，重新开启配网热点。
 *
 * 连接结果通过 wifi_prov_start() 的回调通知。
 *
 * @param ssid      2.4GHz WiFi 名称
 * @param password  密码，无密码传空字符串或 NULL
 * @return ESP_OK 表示已受理；ssid 为空返回 ESP_ERR_INVALID_ARG
 */
esp_err_t wifi_prov_submit_credentials(const char *ssid, const char *password)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    /* 用户填了 WiFi 凭据 = 选了「联网使用」，本地模式到此为止 */
    if (s_local_mode) {
        s_local_mode = false;
        local_flag_save(false);
        ESP_LOGI(TAG, "收到 WiFi 凭据，退出本地模式");
    }

    /* 凭据先放内存里当「待生效」，真的连上了才写进 NVS。
       这样密码打错也不会把原来能用的凭据覆盖掉，设备还能回滚回去。 */
    strncpy(s_pending_ssid, ssid, sizeof(s_pending_ssid) - 1);
    strncpy(s_pending_password, password ? password : "", sizeof(s_pending_password) - 1);
    s_last_reason = 0;          /* 清掉上一次的失败原因 */
    ESP_LOGI(TAG, "收到新凭据: %s", ssid);

    /* 已经连着别的网络：必须先断开当前连接才能改连新的。
       配网热点开着时也一样要走这条延时路径 —— switch_task 里会先把热点收掉，
       把射频让给 STA（单射频下 SoftAP 与 STA 不能同时工作，见 prov_stop_ap）。
       延时 1.5 秒，让调用方（网页）的 HTTP 响应先发出去。 */
    if (wifi_prov_is_connected() || s_fallback_ap || s_provisioning) {
        switch_args_t *a = calloc(1, sizeof(switch_args_t));
        if (a != NULL) {
            strncpy(a->ssid, ssid, sizeof(a->ssid) - 1);
            strncpy(a->password, password ? password : "", sizeof(a->password) - 1);
            s_switching = true;
            if (xTaskCreate(switch_task, "wifi_switch", 3072, a, 5, NULL) == pdPASS) {
                return ESP_OK;
            }
            free(a);
            s_switching = false;
        }
    }

    /* sta_apply 只写配置不发连接，这里要显式发起 */
    if (sta_apply(ssid, password)) {
        sta_connect();
    }
    return ESP_OK;
}
