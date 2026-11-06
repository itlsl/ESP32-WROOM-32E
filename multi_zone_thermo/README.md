# multi_zone_thermo —— 多路温控固件

6 路 NTC 温度采集 + 6 路加热继电器 + OLED 本地显示 + 局域网网页面板 + 阿里云物联网平台 MQTT 远程控制。

- 芯片：ESP32-WROOM-32E（经典款，单射频，AP 与 STA 共用）
- 框架：ESP-IDF v6.1 / C / FreeRTOS
- 分支：`itlsl`

---

## 1. 它能干什么

| 功能 | 说明 |
|------|------|
| 多路测温 | 6 路 NTC 接 ADC1（GPIO36/39/34/35/32/33），**整机共用一个目标温度** |
| 多路加热 | 6 路继电器（GPIO13/14/27/17/18/19，高电平触发），按「实测 < 目标 → 吸合」判定 |
| OLED 显示 | SSD1306 128×64，实时显示 WiFi 名、IP、目标温度、当前温区实测温度与加热状态 |
| 局域网网页 | 仪表盘 + 温控卡片 + 定时设置 + WiFi 切换，端口 80 |
| 定时开关 | 到点自动开关整机温控（每天或指定星期），时间取自网络 SNTP 对时；**网页与云端两端的定时表双向同步** |
| 云端控制 | 阿里云物联网平台：手机 APP 可改模式 / 目标温度 / 开关机 / 手动接管某路继电器，6 路温度与加热状态一并上报 |
| 小程序也要口令 | 小程序走阿里云云端，不经过网页那套登录。它把**设备管理口令的 SHA-256** 下发给设备做认证，设备比对 NVS 里同一个哈希：**一样放行、不一样拒绝**，密码跟网页是同一个。**小程序不登录连温度都看不到** |
| 自恢复 | 断网自动退避重连；连续断网 30 秒自动开备用热点供重新填凭据 |
| 忘记密码的兜底 | 开机后长按 **BOOT 键 8 秒** → 网页任何页面弹确认框 → 只恢复初始口令，或完整恢复出厂设置 |

温控判据（**带回差**）：低于「目标温度 − 模式回差」才开始加热，加热到目标温度才停止，两者之间保持上次状态。
**回差可在网页设置页 / 小程序设置页里按 0.1℃ 调（0~10℃）**，默认：**自动 1℃ / 制热 0.5℃ / 节能 2℃**。
例：目标 27℃、自动、回差 1℃ → 低于 26℃ 升温，到 27℃ 断开，掉回 26℃ 再升温。

模式来自阿里云物模型的 `mode` 属性：`0` 自动 / `2` 制冷 / `3` 制热 / `4` 通风 / `5` 节能。
设备**只能加热**，所以只有「自动」「制热」「节能」允许加热，其余模式一律停止全部加热。

---

## 2. 硬件接线

| 功能 | GPIO | 说明 |
|------|------|------|
| OLED SDA | 21 | I2C，SSD1306，地址 0x3C，400kHz |
| OLED SCL | 22 | |
| 温室1 温度 | 36 | ADC1_CH0，NTC 分压 |
| 温室2 温度 | 39 | ADC1_CH3 |
| 温室3 温度 | 34 | ADC1_CH6 |
| 温室4 温度 | 35 | ADC1_CH7 |
| 温室5 温度 | 32 | ADC1_CH4 |
| 温室6 温度 | 33 | ADC1_CH5 |
| 继电器 1 | 13 | 温室1，**高电平吸合** |
| 继电器 2 | 14 | 温室2 |
| 继电器 3 | 27 | 温室3 |
| 继电器 4 | 17 | 温室4 |
| 继电器 5 | 18 | 温室5 |
| 继电器 6 | 19 | 温室6 |

通道序号 = 温室序号，温度与继电器一一对应。

NTC 分压拓扑（**待原理图确认**）：

```
3V3 ── Rp(10k) ── ADC ── NTC ── GND
ADC 端电压 V = VCC * R_ntc / (Rp + R_ntc)
反解：R_ntc = Rp / (VCC/V - 1)      ← 是「除」，写反了温度会反着走
```

NTC 型号 B395010K（R25 = 10kΩ，B = 3950K）。

> **当前状态：6 路实物传感器已全部接好，6 路都走真实采样（`SENSOR_REAL_MASK = 0x3F`）。**
> 走哪条路径由 `temp_sensors.c` 里的 `SENSOR_REAL_MASK` 逐位决定，
> 某一路传感器临时断开时把对应位清 0，该路改走模拟值兜底，无需改其他代码。
> **没插传感器的通道会被自动识别为开路**（ADC 被上拉到电源轨附近），
> 该路不加热、web 与小程序都显示 `--`，插上传感器即自动恢复，无需改代码重新烧录。
> 上拉电阻 Rp 暂按 10kΩ 假定，实测后要回来校准。

---

## 3. 目录结构

```
multi_zone_thermo/
├── main/                     入口：任务划分、OLED 绘制、周期上报
│   └── README.md
├── components/               组件索引与依赖关系
│   ├── README.md
│   ├── temp_sensors/         6 路 NTC 采集（ADC1），逐路切换真实采样/模拟值
│   ├── relay/                6 路继电器 GPIO 输出（高/低电平触发可配）
│   ├── zone_ctrl/            温控状态机：温度、目标、模式、开关的唯一真源
│   ├── scheduler/            定时任务（到点开关整机）+ SNTP 网络对时
│   ├── wifi_prov/            WiFi 连接与配网（BLE + SoftAP 网页 + 断网兜底热点）
│   │   └── captive_dns.c     captive portal 的 DNS 劫持
│   ├── web_server/           HTTP 服务：仪表盘 / 温控卡片 / 配网页 / captive portal
│   ├── factory_reset/        长按 BOOT 键恢复出厂（忘了密码的物理兜底）
│   ├── aliyun_mqtt/          阿里云 MQTT 接入：签名、连接、凭据 NVS 存取
│   └── aliyun_thing/         物模型映射：zone_ctrl / scheduler ⇄ ALINK JSON
├── partitions.csv            分区表（app 3MB，BLE 协议栈装不进 1MB）
├── sdkconfig                 实际生效的配置（团队共享，入库）
├── sdkconfig.defaults        可复现的基线配置
└── dependencies.lock         第三方组件版本锁定
```

**每个目录都有自己的 README**，写清楚该模块的职责、对外接口、依赖和踩过的坑：

| 文档 | 内容 |
|------|------|
| [`components/README.md`](components/README.md) | 组件索引与依赖关系图 |
| [`components/temp_sensors/README.md`](components/temp_sensors/README.md) | ADC1 通道表、真实/模拟路径切换、NTC 换算 |
| [`components/relay/README.md`](components/relay/README.md) | 继电器引脚表、有效电平 |
| [`components/zone_ctrl/README.md`](components/zone_ctrl/README.md) | 温控判据、模式规则、唯一真源约定 |
| [`components/scheduler/README.md`](components/scheduler/README.md) | 定时任务模型、SNTP 对时、触发判定 |
| [`components/wifi_prov/README.md`](components/wifi_prov/README.md) | 三条恢复路径、单射频约束、备用热点 |
| [`components/web_server/README.md`](components/web_server/README.md) | 路由表、页面状态机、httpd 限制、长按 BOOT 恢复出厂 |
| [`components/factory_reset/README.md`](components/factory_reset/README.md) | BOOT 键监测、恢复出厂清了什么、GPIO0 的三个坑 |
| [`components/aliyun_mqtt/README.md`](components/aliyun_mqtt/README.md) | 阿里云签名规则、连接生命周期、凭据存储 |
| [`components/aliyun_thing/README.md`](components/aliyun_thing/README.md) | 物模型属性表、下发处理、上报打包 |
| [`main/README.md`](main/README.md) | 初始化顺序、周期任务、OLED 版面、协议解析 |

**数据流**：`temp_sensors` 读数 → `zone_ctrl` 判定并驱动 `relay` → `web_server` 与 `aliyun_thing` 只读 `zone_ctrl` 的状态。
依赖方向单一（外层依赖内层），温度/目标/加热状态只有 `zone_ctrl` 一处存放，网页与 APP 不会各存一份而打架。

---

## 4. 编译与烧录

ESP-IDF v6.1 装在 `~/esp/esp-idf`。

```bash
# 交互式终端
idf idf.py -C multi_zone_thermo build
idf idf.py -C multi_zone_thermo flash
idf idf.py -C multi_zone_thermo monitor

# 非交互 shell（Claude Code / 脚本）
. ~/esp/esp-idf/export.sh >/dev/null 2>&1
idf.py -C multi_zone_thermo build
ESPPORT=/dev/ttyUSB0 idf.py -C multi_zone_thermo flash
```

- 板子插在 Windows 上，WSL 里看不到 USB，需要先 `usbipd` 透传（见 `.claude/plugins/esp32/` 的 `esp32:uart` 技能）。
- 串口是独占资源：`monitor` 会占着端口，烧录前先 `tmux kill-session -t esp32-monitor`。
- 改了 `sdkconfig` 后建议 `idf.py -C multi_zone_thermo fullclean` 再重编。
- 烧录成功的判据是日志里的 **`Hash of data verified.`**。

---

## 5. 局域网网页

设备联网后，浏览器打开 **http://<设备IP>/**（IP 也显示在 OLED 左上角，串口日志里能看到）。

**除配网页外，所有页面与接口都要先登录**：用户名固定 `admin`，出厂密码 `123456`。
登录后请到「设置 → 管理密码」改成自己的密码 —— 初始密码是公开的，
谁拿到设备 IP 都能登录并直接操作加热继电器。设备能用初始密码时，
主面板顶部会一直挂一条橙色提醒。

写操作的接口一律是 **POST**（旧版的 GET 写法已全部失效）。
未登录访问页面会跳 `/login`，未登录访问 `/api/*` 返回 401。

### 忘了密码怎么办

**开机后长按板子上的 BOOT 键 8 秒**，网页的**任何页面**（包括登录页）都会弹出确认框：

| 按钮 | 做什么 | 是否重启 |
|------|--------|----------|
| **只恢复初始密码** | 口令回到 `123456`，立即生效；其它设置和 WiFi 都不动 | 不重启 |
| **恢复出厂设置** | 目标温度 / 上限 / 模式 / 回差 / 启用的温室 / 定时任务 / 口令 / WiFi 全部清掉 | 重启，WiFi 需重新配网 |
| **取消** | 什么都不做 | 不重启 |

阿里云三元组**不清**（那是设备身份，清了连不上云）。出厂默认是**关机**，
恢复出厂后不会一上来就按 25℃ 开始加热。

这两个接口免登录（否则就自相矛盾了），安全性靠「只有物理长按 BOOT 8 秒才能触发」，
而且 60 秒后就失效。

| 页面/接口 | 说明 |
|------|------|
| `/` | 仪表盘：6 个温室的实时温度与加热状态（加热中=红字，已达标=蓝字，传感器异常=红色警示）、整机目标温度 |
| 温室配置卡片 | 目标温度大字（只读显示）、模式 / 电源 / 状态三栏、整机开关、±1℃ 调温、模式圆钮（自动 / 制热 / 节能） |
| `/settings` | 齿轮按钮进来的设置页：最高温度上限 + 各功能入口（含「模式回差」入口） |
| `/hyst` | 模式回差页：设置自动 / 制热 / 节能三个模式的回差（0~10℃，精度 0.1℃） |
| `/debug` | 继电器调试页：每个温室一个开关按钮，手动接管加热继电器 |
| `/timer` | 定时设置页：到点自动开关整机温控（每天或指定星期，时分秒） |
| `/wifi-setup` | 配网页面：扫描附近 WiFi、填密码、连接 |
| `/login` | 登录页（用户名 admin，初始密码 123456）。`POST` 提交 `u` / `p` |
| `/logout` | 退出登录。设置页最下面的「退出登录」按钮会先弹确认框 |
| `/password` | 修改管理密码页。`POST /api/password` 只提交 `new1`（不需要旧口令），改完全部会话作废，需重新登录 |
| `/api/auth` | JSON：是否仍在用初始口令、是否已登录 |
| `/api/factory-reset` | JSON：长按 BOOT 是否已触发。`POST` 提交 `action`（`cancel` / `password` / `factory`）。**免登录** |
| `/api/status` | 状态 JSON（温度、加热状态、目标、模式、开关、IP、MQTT 状态、最后一次断线原因、每路手动接管状态） |
| `/api/wifi` | 已保存的 WiFi 凭据（SSID + 密码）。`POST /api/wifi/disconnect` 断开连接并清掉凭据，设备回到配网模式 |
| `/api/scan` | 扫描附近热点（**一次只扫一轮**，反复刷新累积列表） |
| `POST /api/target` | 提交 `value`：设置整机目标温度（-10 ~ 用户设的上限，只取整数），5 秒内上报到云端 |
| `POST /api/maxt` | 提交 `value`：设置目标温度上限（0 ~ 100，只取整数），调低时目标温度一起降下来 |
| `POST /api/mode` | 提交 `mode`：设置模式，只接受 0 自动 / 3 制热 / 5 节能 |
| `POST /api/hyst` | 提交 `mode` / `value`：设置某个模式的回差（℃），value 0~10、精度 0.1 |
| `POST /api/power` | 提交 `on`：整机开关，关掉时所有继电器立即断开 |
| `POST /api/relay` | 提交 `zone` / `state`：手动接管某路继电器（调试用）：zone 1~6，state 0 自动 / 1 强制开 / 2 强制关；zone=0 表示全部路 |
| `/api/timer` | 定时任务列表 + 设备当前时间 + 是否已校时 |
| `POST /api/timer/add` | 提交 `on` / `hour` / `min` / `sec` / `days`：添加定时。days 是星期位掩码（127=每天）。**下一轮周期上报带到云端** |
| `POST /api/timer/del` | 提交 `index`：删除一条定时 |
| `POST /api/timer/toggle` | 提交 `index` / `en`：启用 / 停用一条定时 |
| `/aliyun` | 阿里云接入页：填 ProductKey / DeviceName / DeviceSecret，存进 NVS |
| `/api/aliyun` | GET 读当前配置（**不回显密钥**）／ POST 保存并重连 |
| `/*` | captive portal 兜底：把手机的探测请求 302 到配网页 |

### 继电器调试（手动接管）

`/debug` 页面可以逐路手动开关加热继电器，用来验证接线与继电器本身。

- 进入页面先弹确认框：按下「确定」会关闭整机温控（本来就关着则不动），
  避免调试时温控逻辑同时操作继电器；不点确定页面不会动继电器。
- 每路一个开关按钮：当前吸合显示「已开启 · 点此关闭」，断开显示「已关闭 · 点此开启」。
- 手动接管期间，该路**不受温度判定、模式、整机总开关**的控制 —— 整机关机后仍保持吸合。
- 页面**没有「恢复自动」**按钮（只有重启或直接调 `/api/relay?state=0` 才回到温控逻辑）；
  正常退出路径是：**回主面板或 APP 把整机开关重新打开** ——
  「关→开」跳变会自动清掉全部手动接管，这些路重新交给温控判定。
- 手动状态**不写 NVS**，设备重启后自动回到温控逻辑，避免加热器被永久强制打开。
- 接管状态放在 `zone_ctrl`（不是 web 层）：温控判定每 2 秒刷新一次继电器，
  手动状态放 web 层会被立刻覆盖掉。

> 网页交互类问题（「点了没反应」「跳到旧页面」「按钮错位」）的排查手段：
> 所有页面都带 `Cache-Control: no-store`（防浏览器缓存旧 HTML 执行旧脚本），
> 每个 handler 都打请求日志（路径 + Referer）。

前端每 **4 秒**轮询一次 `/api/status`。

### 定时设置

`/timer` 页面（入口在主面板「温室配置」页签内，实时数据页与设置页都不放入口）
可以到点自动开关整机温控。

- **定时内容**：打开设备 / 关闭设备（整机开关，不是单路继电器）。
- **重复设置**：每天，或自定义指定星期（位掩码，bit0=周日）。
- **时间**：时 / 分 / 秒三级，精度 1 秒（检查周期 1 秒，最大误差 1 秒）。
- 最多 8 条，可临时停用、可删除，掉电保存。
- 页面上有「**1 分钟后测试**」按钮，用设备自己的时间算，方便当场验证。

**网页与云端的定时表双向同步**（定时表是物模型里的 `schedule` 数组属性）：

| 操作 | 结果 | 延迟 |
|------|------|------|
| 网页加 / 删 / 启停定时 | 云端定时表同步变化 | ≤ 5 秒（下一轮周期上报） |
| 云端改定时表 | 设备整体覆盖本地表并回读 | 即时（属性下发） |

- 云端下发的是**一整张表**，不是逐条增量，设备用 `scheduler_replace_all()` 一次性覆盖。
- 断网时定时**照样按本地表执行**，联网后自动与云端对齐。

**设备时间来自网络对时（SNTP，北京时间）**：联网后自动校时，
没对上时间之前定时任务不会执行，页面顶部会显示「尚未校时」。
云端接入也等校时完成才启动 —— 签名里的时间戳取的是系统时间。

---

## 6. 阿里云物联网平台接入

| 项 | 值 |
|------|------|
| 服务器 | `iot-06z00ib7yk3zhca.mqtt.iothub.aliyuncs.com:1883` |
| 设备身份 | ProductKey / DeviceName / DeviceSecret 三元组 |
| clientId | `<pk>.<dn>\|securemode=3,signmethod=hmacsha256,timestamp=<毫秒>\|` |
| username | `<dn>&<pk>` |
| password | `HMAC-SHA256(deviceSecret, 签名原文)` 的小写 hex |
| 上报 topic | `/sys/<pk>/<dn>/thing/event/property/post` |
| 订阅 topic | `/sys/<pk>/<dn>/thing/#`（通配，兼容不同版本的下行路径） |

### 三元组从哪来

**两层来源，NVS 优先：**

| 来源 | 用途 | 入库？ |
|------|------|--------|
| `main/aliyun_key.h`（编译期常量） | 单台开发板直接编译进去，开机即连 | ❌ 已 gitignore |
| 设备网页 → 设置 → 阿里云接入（NVS，namespace `mzt_aliyun`） | 量产时每台设备录入自己的三元组 | ❌ 只存在设备闪存 |

启动逻辑：先读 NVS，没有有效三元组时回退到 `aliyun_key.h`，并把编译期值灌进 NVS。
之后网页改了就覆盖 NVS（所以改了 `aliyun_key.h` 要重新烧录且清一次 NVS 才生效）。

`main/aliyun_key.h.template` 是入库的模板，复制成 `aliyun_key.h` 后填真实值。
设备密钥是敏感信息，别截图转发。设置页不回显已保存的密钥，密钥留空表示沿用旧值。

### 签名规则

签名原文按**参数名字母序**把「参数名 + 参数值」拼起来：

```
clientId<productKey>.<deviceName>  deviceName<deviceName>  productKey<productKey>  timestamp<毫秒时间戳>
```

`password = HMAC-SHA256(deviceSecret, 签名原文)` 的小写 hex。

**签名带时间戳，所以每次重连都要重算**。`espressif/mqtt` v1.1.0 没有运行期改凭据的接口，
因此本项目关掉了客户端自带的自动重连，改由主循环调 `aliyun_mqtt_ensure_connected()` 重建客户端。
（也顺带避开了「在 MQTT 事件回调里销毁自己」的死锁。）

### 物模型

设备侧只有一个整机目标温度，6 路共用。

**可写（云端 → 设备）**

| 属性 | 类型 | 说明 |
|------|------|------|
| `targetTemp` | float | 整机目标温度（℃） |
| `powerSwitch` | bool | 总开关 |
| `mode` | int | `0` 自动 `2` 制冷 `3` 制热 `4` 通风 `5` 节能 |
| `maxTarget` | float | 目标温度上限（℃） |
| `enabledMask` | int | 启用哪些温室，bit0~bit5 |
| `hystAuto` | float | 自动模式回差（℃），0~10，精度 0.1 |
| `hystHeat` | float | 制热模式回差（℃），0~10，精度 0.1 |
| `hystEco` | float | 节能模式回差（℃），0~10，精度 0.1 |
| `manual1`~`manual6` | int | 手动接管 `0` 自动 `1` 强制加热 `2` 强制断开 |
| `schedule` | array\<struct\> | 定时表，最多 8 条 |
| `authPwd` | text | 云端认证：设备管理口令的 SHA-256。**设备只用来比对，绝不回显** |

**只读（设备 → 云端）**

| 属性 | 类型 | 说明 |
|------|------|------|
| `temp1`~`temp6` | float | 各路当前温度（℃） |
| `heater1`~`heater6` | bool | 各路继电器**实际**吸合状态 |
| `authOk` | bool | 本次开机是否已通过云端认证 |
| `authSeq` | int | 云端认证尝试序号，每次尝试加一（诊断用） |
| `authPwd` 回读 | text | 设备回读成 `"<随机串>:ok\|fail"`，小程序靠随机串认领这次的结果，**哈希不回显** |

> `heater`（实际状态）与 `manual`（接管指令）必须分开。若把 `heater` 做成可写，
> App 写「关」之后设备仍会因温度低于目标而吸合，回读又是「开」，写与读互相打架。

`schedule` 的 struct 字段：`enable`(bool) `hour`(int) `minute`(int) `second`(int)
`days`(int 位掩码) `on`(bool) —— 与 `sched_task_t` 一一对应。

### 云端认证：小程序也要口令

小程序走阿里云 OpenAPI，**不经过设备的网页**，网页那套会话登录对它无效 ——
拿到 RAM AK 的人可以直接改目标温度，等于把加热器交出去。

所以小程序登录时要提交设备的管理口令：它把口令的 **SHA-256** 当作 `authPwd` 属性
下发，设备拿它跟 NVS（`mzt_auth`/`pwd`）里那个哈希比对：

| 比对结果 | 设备做什么 |
|----------|-----------|
| 一致 | 记「本次开机已认证」，回读 `authOk=1`，本次开机内放行云端下发 |
| 不一致 | 整条报文拒绝，回读 `authOk=0`，小程序提示密码错误、重新输入 |

两边比的是**同一个**哈希，所以小程序的密码和网页的密码天然一致。

三条约定：

- **`authPwd` 绝不上报**。一旦回显，AK 持有者一次读快照就把口令哈希拿走了。
- **门禁在第一次认证成功之后才启用**，并持久化到 NVS（`mzt_cloud`/`gate`）。
  这样云端物模型还没发布 `authPwd` 属性时，设备行为跟以前完全一样，
  不会把用户堵死；重启后门禁依然生效，光靠重启设备绕不过去。
- **认证有效期到设备重启为止**。小程序启动时用本地存的哈希静默重认证，
  用户不用重复输。改了管理口令会作废云端认证。

> **要发布到云端**：`authPwd`（text，长度 64，读写）、`authOk`（bool，只读）、
> `authSeq`（int，只读）三个属性，
> 用 `node app/multi_zone_thermo/tools/update-thing-model.js` 一条命令导入并发布，
> 不用进阿里云控制台。没发布之前：小程序照常能用（门禁没启用），只是登录会失败。

### 上行（设备 → 云端）

每 5 秒一次，**所有属性打包成一条 ALINK JSON** 发出去（不要一个属性一条，云端对单设备上报有频率限制）：

```json
{"id":"1","version":"1.0","method":"thing.property.post","params":{
  "targetTemp":40.0,"powerSwitch":true,"mode":3,"maxTarget":100.0,"enabledMask":63,
  "temp1":24.7,"temp2":23.1,"temp3":25.0,"temp4":22.8,"temp5":26.3,"temp6":24.0,
  "heater1":true,"heater2":false,"heater3":true,"heater4":false,"heater5":false,"heater6":true,
  "manual1":0,"manual2":0,"manual3":0,"manual4":0,"manual5":0,"manual6":0,
  "schedule":[{"enable":true,"hour":8,"minute":0,"second":0,"days":127,"on":true}]}}
```

传感器读数无效（没插传感器）时，该通道上报 **`-99` 哨兵值**，web 与小程序据此显示 `--`。

> 早前是「整条不上报」—— 那样云端会保留上一次的读数，界面上会一直显示旧温度而不是 `--`。
> 代价是阿里云控制台里的温度曲线会出现 −99 的尖峰，需要在展示层过滤。

### 下行（云端 → 设备）

设备订阅整个 `/thing/` 命名空间，按报文里的 `method` 字段区分：

| `method` | 处理 |
|----------|------|
| `thing.property.set` | 写进 `zone_ctrl` / `scheduler`，然后**回读上报一次** |
| 无 `method` 且含 `params` | 是自己上报的回声，忽略 |

回读用**请求里的同一个 id**，云端才认这次设置「已生效」。

### 定时表

云端下发的是**一整张表**，不是逐条增量，所以 `scheduler_replace_all()` 一次性覆盖。
先整体校验，有一条不合法就整批拒绝 —— 宁可让云端显示「设置失败」重发，
也不能让一半生效一半不生效。

网页上改定时表 → 5 秒内的周期上报把新表带上去；云端改 → 属性下发 → 覆盖本地表。双向最终一致。

### 阿里云接入的三条硬规矩

1. **clientId 首尾的竖线不能少**，少了 broker 直接拒（CONNACK 4）。
2. **timestamp 参与签名**，时间戳硬编码会导致重连被拒 —— 必须每次重建连接时重新算。
3. **必须等 SNTP 对上时间再连**：签名用的是系统时间，没校过时是 1970 年，阿里云会拒。

---

## 7. 配置项

`main/Kconfig.projbuild`（`idf idf.py -C multi_zone_thermo menuconfig`）：

| 配置 | 默认值 | 说明 |
|------|--------|------|
| `MZT_ALIYUN_BROKER` | `iot-06z00ib7yk3zhca.mqtt.iothub.aliyuncs.com` | broker 地址 |
| `MZT_ALIYUN_PORT` | `8883` | 端口，明文 1883 / TLS 8883 |
| `MZT_ALIYUN_SECUREMODE` | `2` | `2` = TLS 直连，`3` = 明文 TCP 直连。写进 clientId 并参与签名，必须与实际连接方式一致 |
| `MZT_ALIYUN_USE_TLS` | `1` | `1` = 用 `mqtts://` 并校验服务器证书 |
| `MZT_RELAY_GPIOS` | `13,14,27,17,18,19` | 继电器引脚，顺序与温度通道一致 |
| `MZT_RELAY_ACTIVE_LOW` | `n` | 勾上 = 低电平吸合。本项目实测为**高电平触发** |
| `LWIP_MAX_SOCKETS` | `32` | lwIP socket 上限，默认 10 太小，httpd 一多连接就拒绝新连接 |

**阿里云三元组不进 `sdkconfig`**（那是入库的共享配置）。两条路：
编译期写进 `main/aliyun_key.h`（已 gitignore），或在设备网页「阿里云接入」页录入并存进
NVS（namespace `mzt_aliyun`，优先于编译期值）。仓库里永远不会出现密钥。

---

## 8. 已知限制与注意事项

- **6 路全部走真实采样**：`SENSOR_REAL_MASK` 为 `0x3F`，6 路 NTC 都接实物传感器。
  某一路临时断开时把对应位清 0，该路改走模拟值兜底（基准 22.0 + 1.3×序号 ℃，带漂移和抖动）。
- **没插传感器的通道显示 `--` 且不加热**：固件能自动识别开路（等效阻值 > 100kΩ
  或电压接近电源轨），上报 `-99` 哨兵值，web 与小程序据此显示 `--`。
  有效温度区间收到 −10 ~ 100℃，低于 −10℃ 也按无效处理。
- **上拉电阻按 10kΩ 假定**：`PULLUP_OHMS` 待实测校准，阻值不对温度会整体偏差。
- **整机只有一个目标温度**：6 路共用，不是每路各自一个（与云端物模型同语义）。
- **目标温度上限默认 40℃**：设置页可调 0~100℃，网页「+」到上限即置灰；
  云端下发超过上限时设备按上限执行，并回读上报把云端显示纠正回上限。
- **温控设定会掉电保存**：目标温度 / 模式 / 总开关存在 NVS（`mzt_ctrl`），
  重启后自动恢复；只有实测温度和加热状态不保存。
- **定时依赖网络对时**：设备没有 RTC，时间全靠 SNTP（北京时间）。
  断网或没对上时间时定时不执行；定时到点关机后不会自己开机，
  要恢复加热得去主面板 / APP 重新打开。
- **SNTP 服务器数**：`CONFIG_LWIP_SNTP_MAX_SERVERS` 已从默认的 1 调到 2
  （`ntp.aliyun.com` + `cn.pool.ntp.org`），定时组件配了 2 台，改回 1 会编译不过。
- **继电器高电平触发**：模块换了（低电平触发）要在 menuconfig 里把 `MZT_RELAY_ACTIVE_LOW` 勾上。
- **ESP32 经典款只有一颗射频**：AP 与 STA 共用，扫描 WiFi 时热点发不出信标，连着热点的客户端可能掉线 —— 所以扫描一次只扫一轮。
- **GPIO 23 没有被用作继电器**：当前继电器只有 6 路（13/14/27/17/18/19），要加第 7 路还需第 7 路 NTC 与对应 GPIO。
- **实测温度的显示精度**：OLED 显示整数，网页与小程序显示一位小数（`24.7℃`）；设定值（目标温度、温度上限）两端都是整数。
- **`PULLUP_OHMS`（分压上拉）按 10kΩ 假定**，待原理图确认。
- **初始密码 `123456` 是公开的**：拿到设备 IP 就能登录并操作加热器，
  直到用户在「设置 → 管理密码」改掉。页面会一直提醒，但挡不住不读提示的人。
- **改完密码忘了**：有物理兜底 —— 开机后长按 BOOT 键 8 秒，网页任何页面（包括登录页）
  都会弹出确认框，可以只恢复初始口令，也可以恢复出厂设置。
  但这条通道要有人在设备旁边按那一下：人不在现场就只剩 `idf.py erase-flash`，
  而那会把 WiFi 配置、阿里云三元组、定时任务、口令全擦掉。
- **恢复出厂设置会清掉 WiFi**：设备重启后开热点 `multi-zone-thermo`（192.168.4.1），需重新配网。
  阿里云三元组**不清**（那是设备身份，清了连不上云）。
  出厂默认是**关机**，不会一恢复就按 25℃ 开始加热。
- **备用热点没有密码**：`wifi_prov` 的 SoftAP 是开放网络（断网 30 秒后自动开的那张也是）。
  配网模式下网页不给登录，所以拿到控制权有限；但设备仍可被改连到别人的热点（流量被劫持）。
- **网页是明文 HTTP**：会话 Cookie 与口令在局域网里是明文传输。
  局域网的威胁模型下可接受；要上公网得给 httpd 配自签证书。
- **flash 加密 / Secure Boot 还没开**：`sdkconfig` 里 `CONFIG_SECURE_FLASH_ENC_ENABLED`、
  `CONFIG_SECURE_BOOT`、`CONFIG_NVS_ENCRYPTION` 都是关的，
  拆机读 flash 能拿到 WiFi 密码与设备三元组（明文存 NVS）。量产前必须开。
- **小程序把阿里云 AK/SK 打进了客户端包**：小程序包可被反编译，
  等于把这组密钥公开了。该 AK 有 `iot:SetDeviceProperty` 权限 —— 能远程改加热目标温度。
  根治要把签名移到服务端（云函数或自有域名代理），本期没做。
  **设备端的云端门禁能挡住「只拿到 AK」的人**：没通过口令认证的云端下发会被设备整条拒绝。
- **门禁启用后，阿里云控制台里手动设置属性会被拒绝**（那些报文不带口令）。
  这条路没有放行入口了 —— 要改设置就从小程序走（小程序会带口令）。
- **云端物模型要发布才有这两个属性**（`authPwd` / `authOk`），
  用 `node app/multi_zone_thermo/tools/update-thing-model.js` 一条命令搞定。
  不发布的话小程序登录不了（门禁也因此不会启用，其它功能照常）。

---

## 9. 开发记录

架构决策与踩坑记录在仓库根的 `memory/` 里：

- `memory/decisions.md` —— 为什么是现在这个设计
- `memory/gotchas.md` —— 踩过的坑与已知的「行不通的做法」
