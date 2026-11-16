/*
 * wifi_prov —— WiFi 连接与配网
 *
 * 提供两条并行的配网路径，最终都收敛到同一份凭据：
 *   1. BLE   —— 官方 protocomm（network_provisioning 组件），手机用 Espressif App
 *   2. SoftAP —— 自建 HTTP 配网页面（web_server 组件），手机浏览器直接填写
 *
 * 凭据优先读本组件自管的 NVS，读不到再回退到 esp_wifi 自身保存的配置。
 * 新凭据「先试后存」：真的连上才写 NVS，切换失败 20 秒自动回滚到原网络。
 *
 * 板子 AP 直连：调用方传入板子热点的 SSID 与密码时，开机直接连那个热点，
 * 优先级**高于** NVS 里保存的旧凭据 —— 设备是终端的专属终端，出厂就该连板子，
 * 不该被「上次配过别的网络」挡住。不传则退回纯配网流程。
 *
 * 平台约束：ESP32 经典款只有一颗射频，AP 与 STA 共用，扫描时 SoftAP 发不出信标，
 * 会让连着热点的客户端掉线，所以扫描一次只扫一轮，列表由调用方反复刷新累积。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_wifi.h"

#ifdef __cplusplus
extern "C" {
#endif

/** WiFi 连接状态变化回调。connected=true 表示已连上并拿到 IP。 */
typedef void (*wifi_prov_state_cb_t)(bool connected, void *ctx);

/** 配网热点自身的地址：手机连上热点后浏览器访问这个 IP */
#define WIFI_PROV_AP_IP       "10.10.20.10"

/** 配网热点网段的掩码 */
#define WIFI_PROV_AP_NETMASK  "255.255.255.0"

/**
 * 初始化并启动 WiFi。
 *
 * 行为：
 *   - NVS 里有「本地模式」标志 → 只开 SoftAP，不连任何路由器（见 wifi_prov_is_local_mode）
 *   - 传了板子 AP 的 SSID → 直接连板子热点，优先级最高
 *   - NVS 里有凭据 → 直接以 STA 模式连接
 *   - 没有凭据 → 同时开启 SoftAP 配网页面与 BLE 配网服务，等待配网
 *   - 连接失败会自动重连；连上后关闭 SoftAP，停止 BLE 配网服务
 *   - 连续断网超过 30 秒会自动开「备用热点」供重新填凭据，期间仍在后台重连原网络
 *
 * @param cb                 连接状态变化回调，可为 NULL
 * @param ctx                回调上下文
 * @param preset_ap_ssid     板子热点的 SSID。传 NULL 或空串表示不直连，走配网流程
 * @param preset_ap_password 板子热点的密码。传 NULL 或空串表示该热点是开放网络
 */
esp_err_t wifi_prov_start(wifi_prov_state_cb_t cb, void *ctx,
                           const char *preset_ap_ssid, const char *preset_ap_password);

/** 当前是否已连上路由器并获得 IP */
bool wifi_prov_is_connected(void);

/** 当前是否处于配网模式（SoftAP 热点已开，用户可用 WIFI_PROV_AP_IP 访问设备填凭据）。
 *  断网回退时自动打开的备用热点也算配网模式。 */
bool wifi_prov_is_provisioning(void);

/** 是否已有可用凭据（NVS 里已保存的，或刚提交还没连上的待生效凭据）。 */
bool wifi_prov_is_provisioned(void);

/**
 * 当前是否处于「本地模式」。
 *
 * 本地模式 = 设备不连任何路由器，只开自己的 SoftAP 热点，用户连上这个热点
 * 访问 WIFI_PROV_AP_IP，用管理口令登录后就在本地控温、配置设备。
 *
 * 与「备用热点」的区别：备用热点是断网时的临时回退（路由器一回来就关掉，
 * 后台仍在重连）；本地模式是用户主动选的持久状态，标志存在 NVS 里，
 * 重启后依然生效，后台也**不**再尝试连接路由器。
 *
 * 本地模式下没有任何云端通道：小程序（走阿里云）与定时任务（要 SNTP 对时）都不可用。
 */
bool wifi_prov_is_local_mode(void);

/**
 * 切到本地模式：不连路由器，只开热点。
 *
 * 会断开当前 WiFi 连接并停止后台重连，把标志写进 NVS（重启后仍然是本地模式）。
 * 已保存的 WiFi 凭据**不删除** —— 用户之后想联网还能切回来。
 *
 * 切换是延时执行的（1.5 秒），给调用方的 HTTP 响应留出发送时间。
 *
 * @return ESP_OK 表示已安排切换
 */
esp_err_t wifi_prov_enable_local_mode(void);

/**
 * 取当前已获取的 IP 地址字符串（未连接时为 "0.0.0.0"）。
 * 断网回退、备用热点开着时返回 SoftAP 的地址 WIFI_PROV_AP_IP。
 * 返回的是内部缓冲，不要释放。
 */
const char *wifi_prov_get_ip(void);

/**
 * 扫描周围的 WiFi 热点（阻塞，约 2 秒）。
 *
 * 一次只扫一轮，并按 BSSID 合并去重。
 *
 * 不能连扫多轮：ESP32 经典款只有一颗射频，AP 与 STA 共用，扫描期间射频要逐信道跳，
 * SoftAP 就发不出信标，连着热点的客户端会判定 AP 失联而掉线（实测连扫 3 轮必掉）。
 * 列表的完整度靠调用方反复刷新来累积。
 *
 * 结果按信号强度从强到弱排序。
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
 * 码值取自 IDF v6 的 wifi_event_sta_disconnect_reason_t，编号与旧版 IDF 不同。
 * 常见值：15=四次握手超时（通常是密码错误）、201=找不到该网络、202=认证失败。
 * 从未断开过则返回 0。
 */
int wifi_prov_get_last_reason(void);

/**
 * 把 reason 码翻译成中文说明。
 *
 * @param reason esp_wifi 的 reason 值
 * @return 常量字符串，调用方不要释放
 */
const char *wifi_prov_reason_text(int reason);

/**
 * 提交 WiFi 凭据（来自 SoftAP 配网页面的表单，或主面板上的「切换 WiFi」）。
 *
 * 凭据先放在内存里当「待生效」，真的连上了才写进 NVS —— 密码打错不会
 * 覆盖掉原来能用的凭据。若当前已连着别的网络，会延时 1.5 秒断开当前连接
 * 再改连新的（让网页的 HTTP 响应先发出去）；20 秒内没连上会自动回滚回原网络。
 * 当前没连着别的网络时直接改连，不做回滚。
 *
 * 连接结果通过 wifi_prov_start() 的回调通知。
 *
 * @param ssid      2.4GHz WiFi 名称
 * @param password  密码，无密码传空字符串或 NULL
 * @return ESP_OK 表示已受理；ssid 为空返回 ESP_ERR_INVALID_ARG
 */
esp_err_t wifi_prov_submit_credentials(const char *ssid, const char *password);

/**
 * 清掉已保存的 WiFi 凭据，让设备回到「没配过网」的状态。
 *
 * 用于恢复出厂设置：清掉之后设备下次启动没有凭据可读，会重新进配网模式。
 * 会连 esp_wifi 自己那份 STA 配置一起清掉，否则下次启动会被收编回来、等于没清。
 *
 * 当前连接会断掉，调用方一般紧接着就重启设备。
 *
 * @return ESP_OK 表示清除成功
 */
esp_err_t wifi_prov_clear_credentials(void);

/**
 * 取已保存的 WiFi 凭据（SSID 与密码）。
 *
 * 设备自己存的密码是明文，这里原样取出。
 * 用来在配网页里显示「连的是哪个网络、密码是什么」。
 *
 * @param ssid          SSID 输出缓冲，可为 NULL
 * @param ssid_size     SSID 缓冲长度
 * @param password      密码输出缓冲，可为 NULL
 * @param password_size 密码缓冲长度
 * @return true 表示取到了
 */
bool wifi_prov_get_credentials(char *ssid, size_t ssid_size,
                               char *password, size_t password_size);

/**
 * 断开当前 WiFi 连接，设备回到配网模式。
 *
 * **会连已保存的凭据一起清掉** —— 不清的话重连任务会把你又连回去。
 * 之后设备没有网络可用，要用手机连它的热点重新配网。
 *
 * 断开是延时执行的（1.5 秒），给调用方的 HTTP 响应留出发送时间。
 *
 * @return ESP_OK 表示已安排断开
 */
esp_err_t wifi_prov_disconnect(void);

#ifdef __cplusplus
}
#endif
