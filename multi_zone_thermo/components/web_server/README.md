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
| GET | `/settings` | 设置页（主面板齿轮按钮的落点）：最高温度上限 + 各功能入口 |
| GET | `/debug` | 继电器调试页：进入时弹确认框（确定后关闭整机温控），每路一个开关按钮，无「恢复自动」（重新打开整机开关即退出调试）。未启用的温室只显示「未启用」，不给按钮 |
| GET | `/zones` | 「启用的温室」页：6 行「温室N + 状态药丸（已启用/未启用）」，点一下立即生效 |
| GET | `/timer` | 定时设置页：列表 + 添加（开关整机 / 每天或指定星期 / 时分秒），带「1 分钟后测试」。**入口只在主面板「温室配置」页签内** |
| POST | `/wifi` | 提交 WiFi 凭据（`ssid`、`password`） |
| GET | `/wifi-setup` | 「切换 WiFi」入口，返回配网页面 |
| GET | `/wifi-cancel` | 放弃切换，302 跳回 `/settings`（配网页从设置页进来） |
| GET | `/api/status` | JSON：页面状态、各温区温度与加热状态、是否启用（`en`）、目标温度、目标温度上限（`maxt`）、模式、开关、连接状态、SSID、IP、MQTT 状态、最后断线原因、每路手动接管状态 |
| GET | `/api/scan` | JSON：附近热点列表（`scanning` 为 true 表示还在扫） |
| GET | `/api/target?value=25` | 设置整机目标温度（-10 ~ 上限，只取整数） |
| GET | `/api/maxt?value=40` | 设置目标温度上限（0~100，只取整数），调低时目标一起降下来 |
| GET | `/api/mode?mode=0\|3\|5` | 设置模式，只接受 0 自动 / 3 制热 / 5 节能 |
| GET | `/api/power?on=1\|0` | 整机温控总开关 |
| GET | `/api/relay?zone=1&state=0` | 手动接管某路继电器（调试用）：zone 1~6，state 0 自动 / 1 强制开 / 2 强制关；zone=0 表示全部路。**未启用的温室返回 400** |
| GET | `/api/zones?mask=63` | 设置启用哪些温室：位掩码，bit0~bit5 = 温室1~6，取值 0~63。0 合法（一路都不用） |
| GET | `/api/timer` | JSON：定时任务列表（每条的 `cloud` 字段表示是否已同步到巴法云）+ 设备当前时间 + 是否已校时（`valid`） |
| GET | `/api/timer/add?on=1&hour=8&min=30&sec=0&days=127` | 添加定时：`on` 1 开机 / 0 关机，`days` 是星期位掩码（bit0=周日…bit6=周六，127=每天）。**同时推送到巴法云 APP** |
| GET | `/api/timer/del?index=0` | 删除第 index 条定时（云端与本地一起删） |
| GET | `/api/timer/toggle?index=0&en=1` | 启用 / 停用第 index 条定时（云端与本地一起改） |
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

`esp_http_server` / `esp_netif` / `wifi_prov` / `bemfa_mqtt` / `zone_ctrl` / `scheduler`。
**数据全部来自 `zone_ctrl`，本组件只读不存**（定时任务除外，存在 `scheduler` 里）。

## 关键约束

- **路由条数受 `max_uri_handlers` 限制**：超了注册返回 `ESP_ERR_HTTPD_HANDLERS_FULL`，
  而启动流程用的是 `ESP_ERROR_CHECK` → `abort()` → 复位 → 再注册失败 → **重启循环**。
  现在是 24，**加路由时必须同步调大**。
- **表单必须做 URL 解码**：前端用 `encodeURIComponent` 编码，
  密码里的特殊字符不解码就是错密码（`%XX` → 字符、`+` → 空格）。
- **`/api/scan` 一次只扫一轮**：结果由标志位交接，不能每次 GET 都重启扫描，
  否则前端永远拿到空列表。
- **captive portal 靠通配路由**：需要 `cfg.uri_match_fn = httpd_uri_match_wildcard`，
  对未注册路径回 302。**具体路径必须排在通配路由前面** ——
  通配匹配是按注册顺序取第一条命中的，排后面就会被通配路由抢走。
- **定时的增删改必须走 `bemfa_timer`，不能直接调 `scheduler`**：
  网页与巴法云 APP 共用同一份定时表，`bemfa_timer` 负责先改云端再改本地。
  直接调 `scheduler` 的话，APP 上不会出现这条定时，下一轮同步还会把它删掉。
  云端操作可能耗时几秒（要发 HTTPS），handler 里会阻塞等结果 ——
  实际请求在 `bemfa_timer` 的同步任务里发出，不在 httpd 处理器的栈上。
- **定时页的按钮点下去要立刻变「xx中…」并置灰**：加一条定时约 5 秒、删一条约 5 秒
  （设备自己发 HTTPS 改云端，TLS 握手就占 3.6 秒）。不加反馈的话用户以为没点上，
  会反复点。`busy` 标志同时让 5 秒一次的自动刷新让路，否则按钮刚变文字就被重新渲染冲掉。
- **手动接管继电器要走 `zone_ctrl`，不能直接碰 `relay`**：
  温控判定每 2 秒刷一次继电器，绕过 `zone_ctrl` 的手动状态会被立刻覆盖掉。
- **进 `/debug` 先确认再动手**：挡板上的「确定」会查一次 `/api/status`，
  整机开着就发 `/api/power?on=0` 关掉，本来就关着则不发。
  挡板没点掉之前不启动 `load()` 轮询，页面不会先去动继电器。
  整机开关的状态仍可从主面板或 APP 改回来，调试页不提供「恢复开机」。
  **重新打开整机开关（`/api/power?on=1`）就是退出调试的动作**：
  `zone_ctrl` 在「关→开」跳变时会清掉全部手动接管，网页层不用管这件事。
- **HTML 必须带 `Cache-Control: no-store`**：固件一更新，浏览器手里还留着旧 HTML，
  点按钮时执行的还是旧脚本 —— 表现为「点了没反应」「跳到旧页面」「按钮错位」，
  而且服务端完全看不到（请求是正常发出的，只是页面是旧的）。所有页面统一走 `send_page()`。
- **`/api/status` 的 `zones` 数组始终是 6 条，不按启用情况裁剪**：调试页要能操作每一路，
  主面板自己在渲染时按 `en` 过滤。后端裁剪的话，调试页会拿不到停用路的行（而且下标会错位）。
- **一路温室都没启用时，实时数据页要给出明确指引**：显示「还没有启用任何温室」并链到设置页，
  不能只是空卡片 —— 用户会以为页面坏了。屏幕会显示 `--`、不加热、不轮播。
- **`/zones` 用状态药丸而不是系统开关滑块**：滑块看着像个装饰，用户不觉得能点。
  按钮上直接写当前状态（绿「已启用」/ 灰「未启用」），点一下切换。
  `.pill` 必须写 `width:auto` —— 公共样式里的 `button` 是 `width:100%`，不覆盖会撑满整行。
- **设置页是各功能入口的落点**：加新功能只往 `PAGE_SETTINGS_HTML` 里加一张卡，
  「启用的温室」(`/zones`) 就走这条路，主面板不放入口。
- **温度无效时显示 `--`**：`/api/status` 里该路温度会是 -99（读数无效），
  前端渲染时判断 `< -50` 就显示 `--`，不显示 `-99℃`。
- **温室编号从 1 开始**：前端 `zones` 数组下标是 0-based，接口要 1-based，
  前端必须传 `i+1`。传 0 会直接 400（后端把 0 当成非法值）。
- **定时设置的入口只有一处**：在主面板「温室配置」页签内（`.cfg` 底部的 `.tlink`），
  实时数据页与设置页都不放入口。定时页的返回链接指向 `/?tab=c`，
  主面板读到 `tab=c` 就自动切到「温室配置」页签，不会把人甩回实时数据页。
- **主面板关整机不弹二次确认**，点了就生效（`/debug` 进页时另有一层确认挡板）。
- **温度上限以 `zone_ctrl` 为准**：网页只负责把 `+` 置灰和拦截超出上限的请求，
  `/api/target` 的上限也是现读 `zone_ctrl_get_max_target()`，不写死数字 ——
  否则网页改高上限后又被写死的 60 挡住。巴法云下发走同一个 setter，同样被截断。
- **取整数查询参数要用 `query_int()`，不能复用 `query_float()`**：
  `query_float()` 是 `strstr` 找子串，查 `"s="` 会命中 `"days="` 里的 `"s="`，
  取到错的值。`query_int()` 先在 query 前补一个 `&` 再按 `&key=` 精确匹配。
- **每个 handler 都要打请求日志**（`log_req()`，带 Referer）：网页交互的问题只能靠这个定位。
  httpd 自带的请求日志是 DEBUG 级，而本项目 `CONFIG_LOG_MAXIMUM_LEVEL=3`（INFO），
  `esp_log_level_set()` 也救不回来 —— 编译期就被裁掉了，只能自己打。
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
