# wifi_prov —— WiFi 连接与配网

负责让设备联网，并保证**任何情况下都能把用户救回来**。

## 出厂直连板子 AP（green_pod 的默认形态）

本项目里设备不是通用 WiFi 设备，而是 **RK3562 终端的专属终端**：
板子开一个 WPA2 加密的热点，ESP32 关联上去拿 DHCP 地址，再连板子上的 TCP 中枢。

所以出厂状态下**配网流程根本用不上** —— SSID 与密码预置在固件里
（Kconfig 的 `CONFIG_GP_AP_SSID` / `CONFIG_GP_AP_PASSWORD`），开机就自动连上。

| 项 | 行为 |
|----|------|
| 预置凭据优先级 | **高于** NVS 里保存的旧凭据。设备是终端的专属终端，出厂就该连板子，不该被「上次配过别的网络」挡住 |
| SSID 留空 | 退回纯配网流程（本文档其余部分描述的就是这个模式） |
| 密码留空 | 板子热点是开放网络（不加密）时用 |
| 连不上时 | **不开备用热点**，射频全部留给 STA 重连。预置模式的凭据在固件里，用户不需要重新填，开热点只会跟 STA 抢天线 |
| 预置凭据的落盘 | **不写**本组件的 NVS。ESP-IDF 自己那份 STA 配置已经存了，重连与「恢复出厂设置」都不受影响 |
| 用户在配网页提交的凭据 | 只在当次运行内生效 —— 下次开机仍优先连板子 AP |

### 加密方式按目标 AP 实际宣告的自适应

启动时扫一次目标 AP，按它**实际宣告**的加密方式决定怎么连：

| 扫到的 | 首轮怎么连 |
|--------|-----------|
| `WPA2_PSK` 等加密方式 | 带密码连（正常情况） |
| `OPEN` | 无密码连 |
| 没扫到 | 无密码连（当作开放网络试一次） |

**首轮连不上就换用配置的密码再试一轮。** 两轮都失败才算真失败。原因：

- 首轮那次扫描可能恰好失败（板子刚起 AP 还没发信标、射频被占、扫描被
  `ESP_ERR_WIFI_STATE` 挡掉）→ 首轮会挑成「无密码」，第二轮用配置的密码兜住

只挑一次的话，这种情况会**永远连不上** —— 特别是板子侧把加密修好之后，
反而可能因为「开机那一次扫描没扫到」而卡住。

两轮是**串行**的，由一个 worker 任务跑完：它发起一次关联、等结果（15 秒超时），
失败了才换方式重来。这样后台重连任务全程避让，不会抢在 worker 前面
把配置改掉（两个任务并发写 esp_wifi 的配置，最终留下哪一份取决于时序）。

> ⚠️ 第二轮**修不了**「AP 的 RSN IE 读不出来」的情况：带密码时 ESP-IDF 会把扫描
> 阈值强制改回 `WIFI_AUTH_WPA2_PSK`，读作 `OPEN` 的 AP 在扫描阶段就被过滤掉。
> 那是板子侧 beacon 的问题，只能等驱动修。

**为什么不能一律用「WPA2 + 密码」**：`threshold.authmode` 会在**扫描阶段**过滤掉加密方式
对不上的 BSS。板子 AP 的 beacon 如果读不出 RSN IE（读成 `OPEN`），阈值设 `WPA2_PSK`
就会把这个 BSS 丢掉 → `esp_wifi_connect` 报 `NO_AP_FOUND`，而扫描却明明看得见它。
设成 `WIFI_AUTH_OPEN` 又会被 ESP-IDF 覆盖回去：

```
W (1282) wifi:Password length matches WPA2 standards, authmode threshold changes
```

（密码长度合规时，ESP-IDF 认为你要用 WPA2，自动把阈值改回 `WIFI_AUTH_WPA2_PSK`。）

所以能走到关联阶段的组合只剩「阈值 `OPEN` + 按扫描结果决定用不用密码」。

> 这个自适应是有价值的：板子侧的加密什么时候修好，设备都不用重烧固件，
> 重启一次就会自动切到带密码的分支。

## 附近 AP 诊断

连不上的时候，连续失败 3 次后会自动扫一轮，把空口上看到的每个 AP 都打出来：

```
附近 AP: "GreenPod" ch6 RSSI -26 加密 OPEN bssid 68:8f:c9:b:xx:xx:xx
```

**为什么需要它**：关联失败的 reason code 只说「没找到这个 AP」（`NO_AP_FOUND`），
不说「看到了什么」。而「看不见」和「看见了连不上」是两个完全不同的问题 ——
前者查驱动发不发信标、后者查加密方式与握手。要分开就必须知道空口上到底有什么。

诊断扫到目标 AP 就停手，把射频让给关联（单射频，扫描期间连不上）。

**一轮只做一次，且扫描期间 STA 完全休息**：

- 一轮只做一次 —— 连续失败时每断一次都会再触发一轮，而扫描占着射频，
  STA 关联根本抢不过。实测「掉线后 11 分钟才连回来」就是这么来的：
  诊断扫描一轮接一轮地饿死关联。**连上之后清零**，下一次掉线还能再诊断。
- 扫描期间 STA 休息 —— 重连任务看到诊断在跑就直接跳过本轮，
  不去跟扫描抢射频。

## 三条恢复路径

| 场景 | 机制 |
|------|------|
| 首次使用（没有凭据） | 自动开配网热点 + BLE 配网服务，等用户填 |
| 临时断网（路由器重启、ISP 抖动） | 两段式重连：前 3 次按 1→2→4 秒快速试，之后固定 60 秒一次，路由器回来自动回网 |
| 凭据失效（密码改了 / SSID 改名 / 路由器没了） | 连续断网 10 秒后自动开**备用热点**，用户连上去重新填凭据 |

> ⚠️ **预置直连模式下不开备用热点**（上表第三条不适用）。凭据写在固件里，
> 不存在「用户得重新填」的场景，开热点的唯一作用是跟 STA 抢那颗射频 ——
> 实测掉线后十几分钟连不回来就是被它拖死的。这个模式下让射频完全归 STA。

## 断网期间热点常开，路由器回来自动切回

> 以下机制针对**纯配网模式**。预置直连模式不走这条路 —— 它压根不开备用热点，
> 断网时射频全给 STA，见上面「三条恢复路径」里的说明。

ESP32 是单射频，SoftAP 与 STA 共用一颗天线，这一条决定了断网时的所有行为：

| 机制 | 做法 | 为什么 |
|------|------|------|
| 热点信道跟随路由器 | 开备用热点前扫一遍网，找到已保存 SSID 所在的信道，把 SoftAP 挪到那个信道（扫不到才用 ch6） | AP 与 STA 不同信道时射频要来回跳，STA 会「关联上了却拿不到 DHCP」。同信道才能共存 |
| 让路窗口 | STA 关联上却拿不到 IP（`IP_EVENT_STA_LOST_IP`）时收掉热点，留 **8 秒**专供 STA 跑完一次完整连接 + DHCP；窗口到期没连上再把热点开回来 | 没有这个窗口，热点关掉 1 秒就被 `retry_task` 重开，STA 永远抢不到一段完整的无干扰时间，设备会卡在热点里再也切不回路由器 |
| 让路窗口内压缩间隔 | 窗口内重连间隔压到 3 秒 | 窗口只有 8 秒，稳态 60 秒的话一次都试不完 |

结果：

- 路由器真不在了 → STA 只会报 `reason=201`，**不触发让路**，备用热点从头到尾常开，手机连着不会掉线。
- 路由器回来了 → STA 关联上，DHCP 被干扰时触发一次让路（关热点 8 秒）→ 连上 → 热点关闭、
  屏幕 IP 换回 STA 地址、终端重连。整个过程设备自己完成，用户不用管。
- 用户主动选了「仅本地使用」→ 本地模式，热点常驻、后台一次都不重连，除非用户在配网页提交 WiFi 凭据。

## 两条配网路径

1. **SoftAP 网页**（主）：手机连热点 `multi-zone-thermo`（开放无密码），浏览器开 `10.10.20.10` 填 WiFi 密码。
2. **BLE 配网**（官方 protocomm）：手机用 Espressif App 走 BLE 协议栈。

两条路径最终都收敛到同一份凭据（NVS 命名空间 `mzt_wifi`，键 `cred`）。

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
bool      wifi_prov_is_provisioning(void);   /* 热点开着，用户可用 10.10.20.10 访问设备 */
bool      wifi_prov_is_provisioned(void);    /* 有过凭据（含待生效的） */
bool      wifi_prov_is_local_mode(void);     /* 本地模式：只开热点，不连路由器 */
const char *wifi_prov_get_ip(void);          /* 当前可访问地址：热点开着=10.10.20.10，联网=STA 地址，都没=0.0.0.0 */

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
| `wifi_prov_disconnect()` | 延时 1.5 秒后：清凭据 → 断开 STA → 进配网模式（开热点 `multi-zone-thermo`） |

两条要记住的：

- **断开必须连凭据一起清**。不清的话重连任务会按重连节奏（稳态 60 秒一次）把你又连回去，
  「断开」等于没断。代价是设备之后没有网络可用，要用手机连它的热点重新配网。
- **`esp_wifi_restore()` 只清 WiFi 自己那份 NVS**（`sta.ssid` / `sta.pswd` 等），
  **不动本项目的其它命名空间** —— 实测过：`mzt_ctrl` / `mzt_sched`
  在断开之后原样还在。但只擦 `mzt_wifi/cred` 是不够的 ——
  `wifi_prov_start()` 会从 `esp_wifi_get_config()` 把 SSID「收编」回来，等于没清。

`captive_dns`（同目录另一个源文件）：

```c
void captive_dns_start(void);   /* 起 DNS 劫持服务器 */
void captive_dns_stop(void);
bool captive_dns_selftest(void);
```

## 依赖

`esp_wifi` / `esp_netif` / `esp_event` / `nvs_flash` / 官方 `network_provisioning` 组件。
不依赖任何项目内组件。

板子 AP 的预置凭据**由调用方传进来**（`wifi_prov_start()` 的最后两个参数），
本组件不读 `sdkconfig.h` —— 编译期常量由 `main` 读取后传入，依赖方向是单向的。
所以这个组件复制到没有对应 Kconfig 项的项目里也能直接编过。

## 关键约束（都是实测踩过的坑）

- **单射频，AP 与 STA 共用**：扫描时射频要逐信道跳，SoftAP 就发不出信标，
  连着热点的客户端会判定 AP 失联而掉线。**所以扫描一次只扫一轮**，
  列表完整度靠调用方反复刷新累积（连扫 3 轮必掉）。
- **开放网络必须显式用 `WIFI_AUTH_OPEN`**：`sta_apply()` 按密码是否为空选 authmode
  （非空 → `WIFI_AUTH_WPA2_PSK`，空 → `WIFI_AUTH_OPEN`）。设成 `WIFI_AUTH_WPA2_PSK`
  时 esp_wifi 会拒绝连不加密的 AP，表现为「一直关联不上」，日志上看不出原因。
- **`esp_wifi_set_config` 的 `ESP_ERR_WIFI_STATE` = 「WiFi still connecting」**：
  不是「内部状态没准备好」，是 **STA 正在连接**。所以：
  - 预置直连模式下必须先清掉 `esp_wifi` 里遗留的旧 STA 配置，
    否则后台重连任务会拿着旧配置去连，把 STA 占在「连接中」，
    挡住 `set_config`（表现为配不上预置的板子 AP，却能连上上次那个路由器）。
  - `set_config` 不用 `ESP_ERROR_CHECK`：撞上连接中就是 abort 复位，太粗暴。
  - 预置配置就位前，后台重连任务要避让（`s_preset_ready`）。
- **清旧 STA 配置要在 STA 启用之前做**：一旦 `esp_wifi_set_mode(WIFI_MODE_STA)`，
  驱动会拿 esp_wifi NVS 里存的旧配置自动发起连接，STA 立刻占在「连接中」，
  之后所有 `set_config` 都撞上 `ESP_ERR_WIFI_STATE`。所以清理放在
  `esp_wifi_start()` 之前（那时 mode 还是 `NULL`，`set_config` 是允许的 ——
  纯配网路径的 `sta_apply()` 也这么调）。
- **扫描要等 STA 接口就绪**：`esp_wifi_set_mode(WIFI_MODE_STA)` 之后立刻扫描会得到
  0 个热点，`set_config` 也会报 `ESP_ERR_WIFI_STATE`。所以预置连接放在
  `STA_START` 事件之后由独立任务接手，不在启动流程里同步做。
- **单射频，扫描与关联互斥**：ESP32 只有一颗射频，扫描期间 STA 没法关联。
  所以「附近 AP 诊断」扫到目标 AP 就立刻停手，把射频让给关联 ——
  目标都看得见了还连不上，问题不在「看不见」。同理，诊断扫描要延后到
  连续失败 3 次之后才启动，前几次留给纯 STA 关联。
- **预置直连模式下不能开备用热点**：单射频，SoftAP 与 STA 共用天线，
  热点开着时 STA 关联几乎不可能成功。而预置模式的凭据在固件里，
  用户不需要重新填 —— 开热点纯属有害。实测：旧固件掉线后开热点 +
  一轮接一轮的诊断扫描，把恢复时间拖到 11 分钟；改掉之后同样的掉线
  由 STA 独占射频，重连是秒级的。
- **找热点信道要用预置 SSID，不能用 NVS 里的旧凭据**：预置模式的目标是
  板子 AP，而 NVS 里存的是上次配过的别的网络。照着旧凭据找信道，
  会把热点开到一个跟板子 AP 不同的信道上。
- **断网时间戳只在「本次断网第一次」打**：重连失败会反复触发 `STA_DISCONNECTED`，
  若每次都刷新断网时刻，备用热点的宽限期永远走不满，兜底逻辑一次都不会触发。
- **`esp_wifi_set_mode()` 在 STA 正在连接时返回 `ESP_ERR_WIFI_CONN`**：
  开备用热点的时机正好可能撞上重连，用 `ESP_ERROR_CHECK` 会直接 abort 复位。
  所以 `ap_start/ap_stop` 只记日志不 abort，开热点前先 `esp_wifi_disconnect()` 并延时 200ms。
- **热点地址固定为 `10.10.20.10`**（`WIFI_PROV_AP_IP`，掩码 `255.255.255.0`）：
  ESP-IDF 默认的 AP 地址是 `192.168.4.1`，DHCP server 的地址池按网关推算，
  所以改地址必须「停 DHCP → `esp_netif_set_ip_info` → 重启 DHCP」，
  只改 `ip_info` 手机拿到的还是旧网段。地址在 `wifi_prov.h` 里定义，
  captive DNS 的绑定地址和网页上的提示都跟着这个宏走。
- **captive DNS 必须绑定 `10.10.20.10` 而不是 `0.0.0.0`**：绑到通配地址会把设备
  自己连上路由器之后的域名解析也一起劫持掉（外网域名就解析不了了）。
- **热点网段必须避开 STA 所在的网段**：设备作为 STA 连板子 AP 时，若备用热点
  与 STA 落在**同一个网段**，lwIP 会把发往 STA 网段的目标地址判给本机的 SoftAP
  接口（目标在本机接口的网段内）—— 表现是「WiFi 连上了，但板子的服务永远连不上」。
  板子 AP 是 `10.10.10.0/24`，本机热点用 `10.10.20.0/24`，两者不能重样。
  板子换网段时，这个宏要一起挪。
- **凭据「先试后存」**：新凭据先放内存当待生效，真的连上了才写 NVS，
  密码打错不会覆盖掉原来能用的凭据；切换场景另有 20 秒看门狗，超时自动回滚到原网络。
- **`esp_wifi_connect()` 返回 `ESP_ERR_WIFI_CONN` / `ESP_ERR_WIFI_STATE` 是正常的**
  （已在连接中 / 已连接），重连循环里要当正常情况跳过，不要刷警告。
- **BLE 配网只在首次配网时启用**：断网回退时开的备用热点**不启 BLE** ——
  那条路从未跑过，而 `network_prov_mgr_*` 是 `ESP_ERROR_CHECK`，失败即 abort 复位。
  **本地模式同样不启 BLE**：用户压根没打算联网，这条路走不通。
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
