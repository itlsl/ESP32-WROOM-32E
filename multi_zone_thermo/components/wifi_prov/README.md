# wifi_prov —— WiFi 连接与配网

负责让设备联网，并保证**任何情况下都能把用户救回来**。

## 三条恢复路径

| 场景 | 机制 |
|------|------|
| 首次使用（没有凭据） | 自动开配网热点，等用户填 |
| 临时断网（路由器重启、ISP 抖动） | 两段式重连：前 3 次按 1→2→4 秒快速试，之后固定 60 秒一次，路由器回来自动回网 |
| 凭据失效（密码改了 / SSID 改名 / 路由器没了） | 连续断网 10 秒后自动开**备用热点**，用户连上去重新填凭据 |

## 断网期间热点常开，路由器回来自动切回

ESP32 是单射频，SoftAP 与 STA 共用一颗天线，这一条决定了断网时的所有行为：

| 机制 | 做法 | 为什么 |
|------|------|------|
| 热点信道跟随路由器 | 开备用热点前扫一遍网，找到已保存 SSID 所在的信道，把 SoftAP 挪到那个信道（扫不到才用 ch6） | AP 与 STA 不同信道时射频要来回跳，STA 会「关联上了却拿不到 DHCP」。同信道才能共存 |
| 让路窗口 | STA 关联上却拿不到 IP（`IP_EVENT_STA_LOST_IP`）时收掉热点，留 **8 秒**专供 STA 跑完一次完整连接 + DHCP；窗口到期没连上再把热点开回来 | 没有这个窗口，热点关掉 1 秒就被 `retry_task` 重开，STA 永远抢不到一段完整的无干扰时间，设备会卡在热点里再也切不回路由器 |
| 让路窗口内压缩间隔 | 窗口内重连间隔压到 3 秒 | 窗口只有 8 秒，稳态 60 秒的话一次都试不完 |

结果：

- 路由器真不在了 → STA 只会报 `reason=201`，**不触发让路**，备用热点从头到尾常开，手机连着不会掉线。
- 路由器回来了 → STA 关联上，DHCP 被干扰时触发一次让路（关热点 8 秒）→ 连上 → 热点关闭、
  屏幕 IP 换回 STA 地址、云端重连。整个过程设备自己完成，用户不用管。
- 用户主动选了「仅本地使用」→ 本地模式，热点常驻、后台一次都不重连，除非用户在配网页提交 WiFi 凭据。

## 配网路径

**SoftAP 网页**（唯一）：手机连热点 `multi-zone-thermo-<设备编号>`（开放无密码），
浏览器开 `10.10.10.10` 填 WiFi 密码。编号由 `device_id` 组件提供，产线烧录进 NVS；
未烧录时热点名只有前缀 `multi-zone-thermo`。

凭据落在 NVS 命名空间 `mzt_wifi`，键 `cred`。

> 蓝牙协议栈已关闭（`CONFIG_BT_ENABLED=n`）。原先的 BLE 配网（官方 protocomm + Espressif App）
> 连同蓝牙栈一起移除，省下 24 KB IRAM + 19.5 KB DRAM。要恢复：把 `sdkconfig` 的
> `CONFIG_BT_ENABLED` 改回 `y`，并从 git 历史取回 `ble_prov_start()` / `ble_prov_stop()` 及调用点。

## 本地模式（用户选「不联网」）

用户在配网页上可以选「仅本地使用」：设备**不连任何路由器**，只开自己的热点，
用户在热点上登录后就能本地控温。

| 项 | 做法 |
|----|------|
| 标志 | NVS `mzt_wifi`/`local`（u8），**持久** —— 重启后依然是本地模式 |
| 开机行为 | 只开 SoftAP + captive DNS，**不读凭据、不发 STA 连接**。WiFi 模式是 `WIFI_MODE_APSTA`（不是纯 AP）—— 纯 AP 没有 STA 接口，扫描会失败，切回联网时选不了网络 |
| 后台重连 | `retry_task` 见到本地模式直接跳过，**一次都不重连** |
| 退出 | 没有单独的退出接口：用户在配网页提交 WiFi 凭据时（`wifi_prov_submit_credentials()`）自动清掉标志并转去连接路由器 |

与「备用热点」的区别：备用热点是断网时的**临时**回退（路由器一回来就关掉，
后台仍在重连）；本地模式是用户主动选的**持久**状态，后台压根不联网。

## 对外接口

```c
esp_err_t wifi_prov_start(wifi_prov_state_cb_t cb, void *ctx);  /* 启动并注册状态回调 */
bool      wifi_prov_is_connected(void);     /* 已连上并拿到 IP */
bool      wifi_prov_is_provisioning(void);   /* 热点开着，用户可用 10.10.10.10 访问设备 */
bool      wifi_prov_is_provisioned(void);    /* 有过凭据（含待生效的） */
bool      wifi_prov_is_local_mode(void);     /* 本地模式：只开热点，不连路由器 */
const char *wifi_prov_get_ip(void);          /* 当前可访问地址：热点开着=10.10.10.10，联网=STA 地址，都没=0.0.0.0 */

int  wifi_prov_scan(wifi_ap_record_t *out, int max);  /* 扫描附近热点（阻塞约 2 秒） */
void wifi_prov_sort_by_rssi(wifi_ap_record_t *list, int n);
int  wifi_prov_get_last_reason(void);        /* 最后一次断开的原因码 */
const char *wifi_prov_reason_text(int reason);

esp_err_t wifi_prov_submit_credentials(const char *ssid, const char *password);

/* 本地模式 */
esp_err_t wifi_prov_enable_local_mode(void);   /* 切到本地模式（延时 1.5 秒执行） */

/* 断开与凭据读取 */
bool      wifi_prov_get_credentials(char *ssid, size_t ssid_size,
                                    char *password, size_t password_size);
esp_err_t wifi_prov_clear_credentials(void);
esp_err_t wifi_prov_disconnect(void);
```

### 断开与凭据

| 接口 | 做什么 |
|------|--------|
| `wifi_prov_get_credentials()` | 取已保存的 SSID 与密码（**明文**，设备自己存的）。配网页用它显示「连的是哪个、密码是什么」 |
| `wifi_prov_clear_credentials()` | 擦掉 `mzt_wifi/cred` 与 `mzt_wifi/local`（本地模式标志），并调 `esp_wifi_restore()` 清掉 ESP-WiFi 自己那份 STA 配置 |
| `wifi_prov_disconnect()` | 延时 1.5 秒后：清凭据 → 断开 STA → 进配网模式（开热点 `multi-zone-thermo-<设备编号>`） |

两条要记住的：

- **断开必须连凭据一起清**。不清的话重连任务会按重连节奏（稳态 60 秒一次）把你又连回去，
  「断开」等于没断。代价是设备之后没有网络可用，要用手机连它的热点重新配网。
- **`esp_wifi_restore()` 只清 WiFi 自己那份 NVS**（`sta.ssid` / `sta.pswd` 等），
  **不动本项目的其它命名空间** —— 实测过：`mzt_ctrl` / `mzt_sched` / `mzt_aliyun`
  在断开之后原样还在。但只擦 `mzt_wifi/cred` 是不够的 ——
  `wifi_prov_start()` 会从 `esp_wifi_get_config()` 把 SSID「收编」回来，等于没清。

`captive_dns`（同目录另一个源文件）：

```c
void captive_dns_start(void);   /* 起 DNS 劫持服务器 */
void captive_dns_stop(void);
bool captive_dns_selftest(void);
```

## 依赖

`esp_wifi` / `esp_netif` / `esp_event` / `nvs_flash`。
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
- **热点地址固定为 `10.10.10.10`**（`WIFI_PROV_AP_IP`，掩码 `255.255.255.0`）：
  ESP-IDF 默认的 AP 地址是 `192.168.4.1`，DHCP server 的地址池按网关推算，
  所以改地址必须「停 DHCP → `esp_netif_set_ip_info` → 重启 DHCP」，
  只改 `ip_info` 手机拿到的还是旧网段。地址在 `wifi_prov.h` 里定义，
  captive DNS 的绑定地址和网页上的提示都跟着这个宏走。
- **captive DNS 必须绑定 `10.10.10.10` 而不是 `0.0.0.0`**：绑到通配地址会把设备
  自己连上路由器之后的域名解析也一起劫持掉（云端域名就解析不了了）。
- **凭据「先试后存」**：新凭据先放内存当待生效，真的连上了才写 NVS，
  密码打错不会覆盖掉原来能用的凭据；切换场景另有 20 秒看门狗，超时自动回滚到原网络。
- **`esp_wifi_connect()` 返回 `ESP_ERR_WIFI_CONN` / `ESP_ERR_WIFI_STATE` 是正常的**
  （已在连接中 / 已连接），重连循环里要当正常情况跳过，不要刷警告。
- **本地模式必须拦住 `sta_start_connect()`**：`esp_wifi` 里可能还留着旧网络的 STA 配置，
  不拦住的话 `STA_START` 事件会把它连上 —— 用户选的「不联网」就形同虚设。
  同理，本地模式下收到 `STA_GOT_IP` 要立刻断开（切模式那一刻刚连上的残留）。

## 相关文件

| 文件 | 内容 |
|------|------|
| `wifi_prov.c` | 连接、重连、配网、备用热点 |
| `captive_dns.c` | captive portal 的 DNS 劫持 |
| `include/wifi_prov.h` | 对外接口 |
| `include/captive_dns.h` | DNS 劫持接口与 `CAPTIVE_DNS_AP_IP` |
