# web_server —— HTTP 服务

一个 httpd 同时干三件事：

1. **仪表盘**：配网完成后，手机/电脑在同一路由器下访问设备 IP，看到 6 个温室的实时温度与加热状态、整机目标温度、模式、开关
2. **配网页面**：未配网时（或点「切换 WiFi」时），手机连上 SoftAP 后访问 `192.168.4.1` 填 WiFi 密码
3. **captive portal 劫持**：把手机的联网探测请求 302 到 `192.168.4.1`，让配网页能自动弹出

页面内容按当前状态自动切换，客户端不需要区分。

## 路由表

| 方法 | 路径 | 说明 |
|------|------|------|
| GET | `/` | 按状态返回：配网页 / 连接中页 / 成功页 / 主面板 |
| POST | `/wifi` | 提交 WiFi 凭据（`ssid`、`password`） |
| GET | `/wifi-setup` | 「切换 WiFi」入口，返回配网页面 |
| GET | `/wifi-cancel` | 放弃切换，302 跳回 `/` |
| GET | `/api/status` | JSON：页面状态、各温区温度与加热状态、目标温度、模式、开关、连接状态、SSID、IP、MQTT 状态、最后断线原因 |
| GET | `/api/scan` | JSON：附近热点列表（`scanning` 为 true 表示还在扫） |
| GET | `/api/target?value=25` | 设置整机目标温度（-10 ~ 60，只取整数） |
| GET | `/api/mode?mode=0\|3\|5` | 设置模式，只接受 0 自动 / 3 制热 / 5 节能 |
| GET | `/api/power?on=1\|0` | 整机温控总开关 |
| GET/HEAD | `/*` | captive portal 兜底：未注册路径 302 到 `192.168.4.1` |

## 对外接口

```c
esp_err_t web_server_start(void);
void      web_server_notify_connected(void);     /* WiFi 连上：切到成功页，3 秒后进主面板 */
void      web_server_notify_disconnected(void);  /* WiFi 断开：页面退回配网页 */
int       web_server_get_temperatures(float *out, int max);
int       web_server_zone_count(void);
void      web_server_set_target(float target);
float     web_server_get_target(void);
```

## 依赖

`esp_http_server` / `esp_netif` / `wifi_prov` / `bemfa_mqtt` / `zone_ctrl`。
**数据全部来自 `zone_ctrl`，本组件只读不存。**

## 关键约束

- **路由条数受 `max_uri_handlers` 限制**：超了注册返回 `ESP_ERR_HTTPD_HANDLERS_FULL`，
  而启动流程用的是 `ESP_ERROR_CHECK` → `abort()` → 复位 → 再注册失败 → **重启循环**。
  现在是 16，**加路由时必须同步调大**。
- **表单必须做 URL 解码**：前端用 `encodeURIComponent` 编码，
  密码里的特殊字符不解码就是错密码（`%XX` → 字符、`+` → 空格）。
- **`/api/scan` 一次只扫一轮**：结果由标志位交接，不能每次 GET 都重启扫描，
  否则前端永远拿到空列表。
- **captive portal 靠通配路由**：需要 `cfg.uri_match_fn = httpd_uri_match_wildcard`，
  对未注册路径回 302。
- **handler 栈不能太小**：handler 里要拼 1KB+ 的 JSON，`cfg.stack_size` 已调到 6144。
- **`/api/` 前缀的路径不能被 captive portal 劫持**，否则前端取不到数据。
- **并发连接数要控制**：lwIP 的 socket 总数有限（`CONFIG_LWIP_MAX_SOCKETS`，
  默认 10 太小，已调到 32）。httpd 的 `max_open_sockets` 收到 4 ——
  面板是单页面轮询，4 个连接够用，留下的 socket 给 MQTT 和 captive DNS。
  socket 耗尽时表现是 `httpd_accept_conn: error in accept (23)`（EMFILE），
  新连接直接被拒，页面看着像「网站打不开」。

## 相关文件

| 文件 | 内容 |
|------|------|
| `web_server.c` | 页面状态机、路由表、HTML/CSS/JS、JSON 接口 |
| `include/web_server.h` | 对外接口与路由说明 |
