/*
 * wifi_prov —— WiFi 连接与配网
 *
 * 提供两条并行的配网路径，最终都收敛到同一份凭据：
 *   1. BLE   —— 官方 protocomm（network_provisioning 组件），手机用 Espressif App
 *   2. SoftAP —— 自建 HTTP 配网页面（web_server 组件），手机浏览器直接填写
 *
 * 凭据优先读本组件自管的 NVS，读不到再回退到 esp_wifi 自身保存的配置。
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "esp_wifi.h"

#ifdef __cplusplus
extern "C" {
#endif

/** WiFi 连接状态变化回调。connected=true 表示已连上并拿到 IP。 */
typedef void (*wifi_prov_state_cb_t)(bool connected, void *ctx);

/**
 * 初始化并启动 WiFi。
 *
 * 行为：
 *   - NVS 里有凭据 → 直接以 STA 模式连接
 *   - 没有凭据 → 同时开启 SoftAP 配网页面与 BLE 配网服务，等待配网
 *   - 连接失败会自动重连；连上后关闭 SoftAP，停止 BLE 配网服务
 *
 * @param cb   连接状态变化回调，可为 NULL
 * @param ctx  回调上下文
 */
esp_err_t wifi_prov_start(wifi_prov_state_cb_t cb, void *ctx);

/** 当前是否已连上路由器并获得 IP */
bool wifi_prov_is_connected(void);

/** 当前是否处于配网模式（SoftAP 热点已开，用户可用 192.168.4.1 访问设备填凭据）。
 *  断网回退时自动打开的备用热点也算配网模式。 */
bool wifi_prov_is_provisioning(void);

/** 是否已保存过 WiFi 凭据 */
bool wifi_prov_is_provisioned(void);

/**
 * 取当前已获取的 IP 地址字符串（未连接时为 "0.0.0.0"）。
 * 断网回退、备用热点开着时返回 SoftAP 的地址 192.168.4.1。
 * 返回的是内部缓冲，不要释放。
 */
const char *wifi_prov_get_ip(void);

/**
 * 扫描周围的 WiFi 热点（阻塞，约 2~5 秒）。
 *
 * 会连扫多轮并按 BSSID 合并去重 —— 一次全信道扫描在拥挤环境下容易漏掉热点，
 * 多扫几轮能显著提高完整度。结果按信号强度从强到弱排序。
 *
 * AP 模式下同样可用（ESP32 的 STA 在 AP 开启时仍能扫描）。
 *
 * @param out  结果数组
 * @param max  数组长度
 * @return 找到的热点数，失败返回 -1
 */
int wifi_prov_scan(wifi_ap_record_t *out, int max);

/** 按 RSSI 降序排序（信号强的排前面） */
void wifi_prov_sort_by_rssi(wifi_ap_record_t *list, int n);

/**
 * 取最后一次断开的原因码（esp_wifi 的 reason）。
 * 常用值：2=AUTH_FAIL 密码错，3=AP_NOT_FOUND 找不到路由器，201=HANDSHAKE_TIMEOUT 握手超时。
 * 从未断开过则返回 0。
 */
int wifi_prov_get_last_reason(void);

/** 把 reason 码翻译成中文说明。 */
const char *wifi_prov_reason_text(int reason);

/**
 * 提交 WiFi 凭据（来自 SoftAP 配网页面的表单，或主面板上的「切换 WiFi」）。
 *
 * 凭据先放在内存里当「待生效」，真的连上了才写进 NVS —— 密码打错不会
 * 覆盖掉原来能用的凭据。若当前已连着别的网络，会延时 1.5 秒断开当前连接
 * 再改连新的（让网页的 HTTP 响应先发出去）；20 秒内没连上会自动回滚回原网络。
 *
 * 连接结果通过 wifi_prov_start() 的回调通知。
 *
 * @param ssid      2.4GHz WiFi 名称
 * @param password  密码，无密码传空字符串或 NULL
 */
esp_err_t wifi_prov_submit_credentials(const char *ssid, const char *password);

#ifdef __cplusplus
}
#endif
