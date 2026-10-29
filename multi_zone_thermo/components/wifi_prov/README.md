# wifi_prov —— WiFi 连接与配网

负责让设备联网，并保证**任何情况下都能把用户救回来**。

## 三条恢复路径

| 场景 | 机制 |
|------|------|
| 首次使用（没有凭据） | 自动开配网热点 + BLE 配网服务，等用户填 |
| 临时断网（路由器重启、ISP 抖动） | 无限退避重连（1→2→4→8→16→30 秒封顶），路由器回来自动回网 |
| 凭据失效（密码改了 / SSID 改名 / 路由器没了） | 连续断网 30 秒后自动开**备用热点**，用户连上去重新填凭据 |

## 两条配网路径

1. **SoftAP 网页**（主）：手机连热点 `multi-zone-thermo`（开放无密码），浏览器开 `192.168.4.1` 填 WiFi 密码。
2. **BLE 配网**（官方 protocomm）：手机用 Espressif App 走 BLE 协议栈。

两条路径最终都收敛到同一份凭据（NVS 命名空间 `mzt_wifi`，键 `cred`）。

## 对外接口

```c
esp_err_t wifi_prov_start(wifi_prov_state_cb_t cb, void *ctx);  /* 启动并注册状态回调 */
bool      wifi_prov_is_connected(void);     /* 已连上并拿到 IP */
bool      wifi_prov_is_provisioning(void);   /* 热点开着，用户可用 192.168.4.1 访问设备 */
bool      wifi_prov_is_provisioned(void);    /* 有过凭据（含待生效的） */
const char *wifi_prov_get_ip(void);          /* 当前可访问地址 */

int  wifi_prov_scan(wifi_ap_record_t *out, int max);  /* 扫描附近热点（阻塞约 2 秒） */
void wifi_prov_sort_by_rssi(wifi_ap_record_t *list, int n);
int  wifi_prov_get_last_reason(void);        /* 最后一次断开的原因码 */
const char *wifi_prov_reason_text(int reason);

esp_err_t wifi_prov_submit_credentials(const char *ssid, const char *password);
```

`captive_dns`（同目录另一个源文件）：

```c
void captive_dns_start(void);   /* 起 DNS 劫持服务器 */
void captive_dns_stop(void);
bool captive_dns_selftest(void);
```

## 依赖

`esp_wifi` / `esp_netif` / `esp_event` / `nvs_flash` / 官方 `network_provisioning` 组件。
不依赖任何项目内组件。

## 关键约束（都是实测踩过的坑）

- **单射频，AP 与 STA 共用**：扫描时射频要逐信道跳，SoftAP 就发不出信标，
  连着热点的客户端会判定 AP 失联而掉线。**所以扫描一次只扫一轮**，
  列表完整度靠调用方反复刷新累积（连扫 3 轮必掉）。
- **断网时间戳只在「本次断网第一次」打**：重连失败会反复触发 `STA_DISCONNECTED`，
  若每次都刷新断网时刻，备用热点的宽限期永远走不满，兜底逻辑一次都不会触发。
- **`esp_wifi_set_mode()` 在 STA 正在连接时返回 `ESP_ERR_WIFI_CONN`**：
  开备用热点的时机正好可能撞上重连，用 `ESP_ERROR_CHECK` 会直接 abort 复位。
  所以 `ap_start/ap_stop` 只记日志不 abort，开热点前先 `esp_wifi_disconnect()` 并延时 200ms。
- **captive DNS 必须绑定 `192.168.4.1` 而不是 `0.0.0.0`**：绑到通配地址会把设备
  自己连上路由器之后的域名解析也一起劫持掉（巴法云域名就解析不了了）。
- **凭据「先试后存」**：新凭据先放内存当待生效，真的连上了才写 NVS，
  密码打错不会覆盖掉原来能用的凭据；切换场景另有 20 秒看门狗，超时自动回滚到原网络。
- **`esp_wifi_connect()` 返回 `ESP_ERR_WIFI_CONN` / `ESP_ERR_WIFI_STATE` 是正常的**
  （已在连接中 / 已连接），重连循环里要当正常情况跳过，不要刷警告。
- **BLE 配网只在首次配网时启用**：断网回退时开的备用热点**不启 BLE** ——
  那条路从未跑过，而 `network_prov_mgr_*` 是 `ESP_ERROR_CHECK`，失败即 abort 复位。

## 相关文件

| 文件 | 内容 |
|------|------|
| `wifi_prov.c` | 连接、重连、配网、备用热点 |
| `captive_dns.c` | captive portal 的 DNS 劫持 |
| `include/wifi_prov.h` | 对外接口 |
| `include/captive_dns.h` | DNS 劫持接口与 `CAPTIVE_DNS_AP_IP` |
