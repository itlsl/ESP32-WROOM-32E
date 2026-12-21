<p align="center">
  <img src="docs/assets/hardware/产品图.jpg" alt="multi_zone_thermo 多温区温控整机" width="520">
</p>

<h1 align="center">multi_zone_thermo 多路多温区温控</h1>

<p align="center">
  六路 NTC 测温 + 六路加热继电器 + OLED 本地显示 + 局域网网页 + 阿里云物联网平台
</p>

<p align="center">
  <a href="#概述">概述</a> ·
  <a href="#界面预览">界面预览</a> ·
  <a href="#硬件设计">硬件设计</a> ·
  <a href="#软件设计">软件设计</a><br>
  <a href="#3d-外壳设计">3D 外壳设计</a> ·
  <a href="#致谢">致谢</a>
</p>

---

## 概述

**multi_zone_thermo** 是一套自研的 ESP32 温室温控固件。

**要解决的问题**：种植大棚里每个温区的温度不一样，太阳晒得多的那间偏热、阴面那间偏冷。
用一个温控器只能按一个温度点开合整个棚，浪费电还控不准；想分区控温，
市面上的方案要么一台机顶多带一路，要么必须配网关和云平台，断网就废。

**它的做法**：一块 ESP32 带 **6 支 NTC + 6 路加热继电器**，每路 NTC 量自己那间的温度、
每路继电器管自己那间的加热丝。整机共用一个目标温度，低于目标就加热、到目标就断，
每路各按自己的实测值独立判定 —— 一台机器顶六台，省下五个控制器的钱和五个电源。

<p align="center">
  <a href="https://www.bilibili.com/video/BV1hSWB6dEr6/" target="_blank">
    <img src="docs/assets/videos/多温室温控协同V2.0-封面.jpg" alt="multi_zone_thermo 温控系统介绍视频封面" width="560">
  </a>
</p>

<p align="center">
  <sub>▶️ 点击封面，在哔哩哔哩观看完整演示</sub>
</p>

**它能做什么**

- **六路独立测温与加热** —— ADC1 采六路 NTC，中位数 + 一阶低通两层去抖，
  每路温度、加热状态、启用状态各自独立。
- **带回差的温控判据** —— 「目标 − 回差」才启动加热，到目标才停。
  回差按模式分别可调（自动 / 制热 / 节能），0~10℃、精度 0.1℃。
- **本地网页控制台** —— 手机或电脑连上设备 IP，浏览器直接开：看六路实时温度、
  在「温室配置」页签里改目标温度 / 切模式 / 开关整机、设定时、
  勾选启用哪些温室、逐路调试继电器。
- **阿里云物联网平台接入** —— 网页「阿里云接入」页填三元组，小程序在手机上就能看温度、
  改目标、切模式、开关机，不用每次都开热点连局域网。
- **本地网页 OTA 升级** —— 浏览器上传 `.bin` 即可升级，双 app 分区，写坏不会变砖。
- **忘了密码有物理兜底** —— 开机后长按板子上的 BOOT 键 8 秒，网页任何页面弹确认框，
  可以只恢复初始口令，也可以恢复出厂重配。
- **产线批量预置** —— 一条脚本把「设备编号 + 阿里云三元组」写进设备，
  一台一号，热点名和 OLED 上都认得出来。

**硬件**：ESP32-WROOM-32E · SSD1306 128×64 OLED · SHT4x 环境温湿度 ·
6 路 NTC（ADC1）· 6 路加热继电器（高电平触发）· BOOT 键

**当前边界**：设备**只能加热**，制冷 / 通风模式收到也不动作；
`components/llm`（本地大模型）与 `components/bt_config`（蓝牙配网）目前只有占位目录、**没有代码**。

---

## 界面预览

### Web 界面

浏览器打开设备的局域网 IP 即用，无需安装 App。IP 同时显示在 OLED 右上角。

| 实时数据 | 温室配置 | 启用的温室 |
|---|---|---|
| <img src="docs/assets/screenshots/web实时数据.png" width="230"> | <img src="docs/assets/screenshots/web温室配置.png" width="230"> | <img src="docs/assets/screenshots/web启用温室.png" width="230"> |
| **实时数据** —— 六路实时温度与加热状态、环境温湿度、WiFi / MQTT 状态 | **温室配置** —— 整机目标温度大字、模式（自动 / 制热 / 节能）、电源总开关、±1℃ 调温、当前状态 | **启用的温室** —— 勾选哪些温室真正装了加热器；没启用的路不参与加热判定 |

| 模式回差 | 定时设置 | 继电器调试 |
|---|---|---|
| <img src="docs/assets/screenshots/web模式回差设置界面.png" width="230"> | <img src="docs/assets/screenshots/web定时设置.png" width="230"> | <img src="docs/assets/screenshots/web继电器调试.png" width="230"> |
| **模式回差** —— 自动 / 制热 / 节能分别设回差，0~10℃、步进 0.1℃ | **定时设置** —— 到点自动开关整机温控，每天或指定星期，最多 8 条 | **继电器调试** —— 逐路手动接管加热继电器，用来验证接线 |

| 固件 OTA | 阿里云接入 | 设置 |
|---|---|---|
| <img src="docs/assets/screenshots/web固件升级.png" width="230"> | <img src="docs/assets/screenshots/web阿里云接入.png" width="230"> | <img src="docs/assets/screenshots/web设置界面.png" width="230"> |
| **固件 OTA** —— 上传 `.bin` 完成本地升级，双分区保护 | **阿里云接入** —— 填 ProductKey / DeviceName / DeviceSecret 存进设备 NVS（密钥不回显，留空=沿用旧值） | **设置** —— 温度上限、各功能入口（含管理密码、「启用的温室」）、退出登录 |

| 配网页 | 登录 |
|---|---|
| <img src="docs/assets/screenshots/web网络配置.png" width="230"> | <img src="docs/assets/screenshots/Web登陆界面.png" width="230"> |
| **配网页** —— 先选「连路由器」还是「仅本地使用」，再扫网填密码 | **登录** —— 用户名 `admin`，初始口令 `123456`（建议立刻改）；改口令在「设置 → 管理密码」 |

**两种使用方式**（只在配网页上二选一）：

| 选项 | 设备做什么 | 用户怎么访问 |
|---|---|---|
| **连接路由器（联网使用）** ← 第一张 | 填 WiFi 密码连上 | 用 OLED 上显示的 IP 访问；云端与定时需要联网 |
| **仅本地使用（不联网）** ← 第二张 | 输完管理口令就切本地模式：不连路由器，只开自己的热点 `multi-zone-thermo` | 手机连上热点，浏览器开 `10.10.10.10`，用管理密码登录 |

本地模式是**持久**的（标志存 NVS，重启依然生效），OLED 左上角显示 `LOCAL`；
此模式下云端与定时不可用。切回联网：主面板横幅 →「点这里连接路由器」。

### 微信小程序界面

配套小程序走阿里云 OpenAPI，**不经过设备网页**，因此小程序要单独输一次设备的管理口令
（设备比对的是同一个 SHA-256 哈希，两边密码天然一致）。不登录连温度都看不到。

| 小程序首页 | 温室配置 | 启用的温室 |
|---|---|---|
| <img src="docs/assets/screenshots/微信小程序首页.jpg" width="230"> | <img src="docs/assets/screenshots/微信小程序温度管理.jpg" width="230"> | <img src="docs/assets/screenshots/微信小程序启用温室.jpg" width="230"> |
| **首页（实时数据）** —— 六路实时温度、徽标三态（已达标 / 加热中 / 传感器异常） | **温室配置** —— 整机目标温度大字、模式、电源总开关、±1℃ 调温、当前状态 | **启用的温室** —— 勾选哪些温室真正装了加热器；没启用的路不参与加热判定 |

| 定时设置 | 模式回差 | 继电器调试 |
|---|---|---|
| <img src="docs/assets/screenshots/微信小程序定时管理.jpg" width="230"> | <img src="docs/assets/screenshots/微信小程序模式回差.jpg" width="230"> | <img src="docs/assets/screenshots/微信小程序继电器调试.jpg" width="230"> |
| **定时设置** —— 增删启停定时任务，与网页、云端三处同步 | **模式回差** —— 与网页同一套回差设置 | **继电器调试** —— 逐路手动接管加热继电器 |

| 云端接入 | 设置 | 登录 |
|---|---|---|
| <img src="docs/assets/screenshots/微信小程序云端接入.jpg" width="230"> | <img src="docs/assets/screenshots/微信小程序设置.jpg" width="230"> | <img src="docs/assets/screenshots/微信小程序登陆.jpg" width="230"> |
| **云端接入** —— 填 AccessKeyId / AccessKeySecret，存进**本机沙箱**（不进小程序包、不进 git） | **设置** —— 温度上限、各功能入口（含「启用的温室」）、退出登录 | **登录** —— 提交设备管理密码（设备比对同一个 SHA-256 哈希），不登录连温度都看不到 |

小程序源码在 [`app/multi_zone_thermo/`](../app/multi_zone_thermo/)，
详见[它的 README](../app/multi_zone_thermo/README.md)。

### 屏幕界面

128×64 单色 OLED，每秒重画一次。左边是整机设定，右边是当前轮播到的温区实测值。

<p align="center">
  <img src="docs/assets/screenshots/OLED屏幕.jpg" alt="OLED 实拍" width="380">
</p>

```
┌────────────────────────────────┐
│ WiFiSSID            192.168.1.8│  ← 行1：WiFi 名 / IP（本地模式显示 LOCAL）
│                     #01         │  ← 右上角：设备编号（未烧录显示 --）
│   SET          Z3      24.7    │  ← 行2-4：目标温度 | 温区号 + 实测温度
│   27.0°C              ●        │  ← 大字温度 + 加热圆点
│                                │
│ MQTT                        1 2 3 4 5 6│  ← 行5：MQTT/HTTP + 六路加热指示格
└────────────────────────────────┘
```

| 区域 | 显示什么 |
|---|---|
| 行 1 左 | WiFi SSID（放不下截断加 `...`）；本地模式 `LOCAL`，配网态 `AP`，未连接 `---` |
| 行 1 右 | 局域网 IP；行 1 右上角是设备编号 `#01` |
| 行 2-4 左 | `SET` 标签 + 整机目标温度（字号按位数自适应） |
| 行 2-4 右 | `Z<n>` 当前温区号 + 加热圆点 + 该路实测温度（大字） |
| 行 5 左 | `MQTT`（云端已连）或 `HTTP`（网页服务已起） |
| 行 5 右 | 六路加热指示格：**实心方块 + 反白路号** = 正在加热；空心方框 = 正常未加热；`X` = 读数无效；空格 = 该路未启用 |

---

## 硬件设计

![硬件图](docs/assets/hardware/硬件图.jpg)

### 原理图设计

![原理图](docs/assets/hardware/原理图图片.png)

> 原理图源文件：[`hardware/SCH_Schematic1_2026-12-21.pdf`](hardware/SCH_Schematic1_2026-12-21.pdf)

**接线表**：

| 功能 | GPIO | 说明 |
|---|---|---|
| OLED SDA | 21 | I2C 控制器 0，SSD1306，地址 0x3C，400kHz |
| OLED SCL | 22 | |
| SHT4x SDA | 4 | I2C 控制器 1，SHT40/41/45，地址 0x44，100kHz |
| SHT4x SCL | 5 | ⚠️ GPIO5 是 strapping 脚，见[已知限制](#已知限制) |
| 温室 1~6 温度 | 36 / 39 / 34 / 35 / 32 / 33 | ADC1_CH0 / 3 / 6 / 7 / 4 / 5，NTC 分压 |
| 继电器 1~6 | 13 / 14 / 27 / 17 / 18 / 19 | 对应温室 1~6，**高电平吸合** |
| BOOT 键 | 0 | strapping 脚，**开机后**长按 8 秒触发恢复出厂 |

**通道序号 = 温室序号 = 温度通道序号**，三者一一对应。

NTC 分压拓扑与换算：

```
3V3 ── Rp(10k) ── ADC ── NTC ── GND
ADC 端电压 V = VCC * R_ntc / (Rp + R_ntc)
反解：R_ntc = Rp / (VCC/V - 1)      ← 是「除」，写反了温度会反着走
```

NTC 型号 B395010K（R25 = 10kΩ，B = 3950K）。上拉电阻 Rp **暂按 10kΩ 假定**，待实测校准。

### PCB 设计

自研 PCB「温控继电器 V2.0」：ESP32-WROOM-32E + 6 路 SONGLE SRD-05VDC-SL-A 继电器
（10A 250VAC），「温室 1~6」接线端子、BOOT / RESET 键、烧录与 UART 排针。

![硬件PCB-T](docs/assets/hardware/硬件PCB-T.png)
![硬件PCB-B](docs/assets/hardware/硬件PCB-B.png)
![硬件PCB预览](docs/assets/hardware/硬件PCB预览.png)

<p align="center">
  <img src="docs/assets/hardware/硬件图.jpg" alt="multi_zone_thermo 温控继电器 PCB" width="520">
</p>

---

## 软件设计

### 系统架构

<p align="center">
  <img src="docs/assets/diagrams/系统流程图.png" alt="系统架构图" width="680">
</p>

> 系统流程图文件：[`docs/assets/diagrams/系统流程图.pdf`](docs/assets/diagrams/系统流程图.pdf)

分两层，依赖只向内流动：

| 层 | 组件 | 职责 |
|---|---|---|
| 接入层 | `web_server` / `aliyun_mqtt` / `aliyun_thing` / `wifi_prov` | 网页控制台、阿里云接入、配网与热点 |
| 领域层 | `zone_ctrl` / `temp_sensors` / `relay` / `scheduler` / `sht4x` | 温控判定、采集、执行、定时、环境温湿度 |

支撑组件：`device_id`（设备编号）、`factory_reset`（长按 BOOT 恢复出厂）。

**核心约定：温度 / 目标 / 加热状态只有 `zone_ctrl` 一处存放。**
网页和小程序都只读它，不各存一份 —— 否则两个入口会互相打架。

数据全在设备本地 NVS（WiFi 凭据、定时表、目标温度、回差、启用温区、阿里云三元组、
口令哈希、设备编号），**除小程序那条链路外不依赖任何自建服务端**。

**一次网页改温度的链路**：

```mermaid
sequenceDiagram
    autonumber
    participant U as 用户
    participant W as web_server
    participant Z as zone_ctrl
    participant R as relay

    U->>W: POST /api/target { value: 27 }
    W->>Z: zone_ctrl_set_target(27)
    Z->>Z: 写 NVS（mzt_ctrl/state）
    Note over Z: 每 2 秒的温控判定轮<br/>比对实测温度与目标−回差
    Z->>R: 低于阈值 → 该路吸合
    R-->>U: 继电器闭合，加热开始
```

### FreeRTOS 实时任务

固件一共起 **14 个线程**。这张表是读懂整个工程的前提 ——「谁在什么时候碰哪块数据」
决定了所有并发问题的位置。完整说明见 [`main/README.md`](main/README.md)。

| 线程 | 栈 | 优先级 | 干什么 |
|---|---|---|---|
| `app_main` | 3.5KB | — | **主循环**：2 秒采样+温控判定、1 秒刷 OLED、5 秒轮播温区、5 秒云端上报 |
| `temp_sensor` | 3KB | 4 | 每秒采一轮六路 NTC（8 样本中位数 + EMA 低通） |
| `sht4x` | 3KB | 4 | 每 2 秒采一次环境温湿度并缓存 |
| `sched` | 3KB | 4 | **每秒扫一遍**定时任务表 |
| `boot_key` | 3KB | 4 | 轮询 BOOT 键，判长按 8 秒 |
| `captive_dns` | 4KB | 4 | 劫持 DNS，把手机导向配网页 |
| `wifi_scan` | 4KB | 4 | 扫描附近 WiFi，一次只扫一轮 |
| `ap_close` / `wifi_rollback` / `wifi_retry` / `wifi_local` / `wifi_disc` / `wifi_switch` | 3~4KB | 5 | **一次性任务**：关热点 / 切网回滚 / 断网重连 / 切本地模式 / 断开 / 换网 |
| `ota_restart` | 2KB | 5 | OTA 写完后延时 1.5 秒复位 |

后七个是**按需创建、用完即走**的 —— 关热点是瞬时动作，扫描占射频不能常驻。

**两条要记住的并发结论**：

- **httpd 是单任务** → 两个网页请求不会并发，web 层不需要考虑请求间竞争。
- **温控判定在主循环里，云端下行在 MQTT 回调里** → 两者都写 `zone_ctrl`，
  所以 `zone_ctrl` 内部自带锁；**云端下行不直接碰继电器**，一律经 `zone_ctrl`，
  保证「谁写都走同一条判定路径」。

### 源码导览

```
multi_zone_thermo/
├── main/          入口层：初始化编排、主循环、OLED 绘制、周期上报
├── components/    13 个组件目录（11 个有代码，llm / bt_config 是空壳占位）
├── tools/         主机端脚本：产线预置、页面 JS 语法检查
├── docs/          README 素材（截图 / 架构图）
└── partitions.csv 分区表：ota_0 / ota_1 双 4MB app 分区 + spiffs
```

| 组件 | 干什么 | 细节 |
|---|---|---|
| [`temp_sensors`](components/temp_sensors/) | 六路 NTC 采集（ADC1）：中位数 + EMA 去抖、开路识别 | [README](components/temp_sensors/README.md) |
| [`sht4x`](components/sht4x/) | SHT4x 环境温湿度（I2C1），2 秒采样一次并缓存 | [README](components/sht4x/README.md) |
| [`relay`](components/relay/) | 六路继电器 GPIO 输出（高 / 低电平触发可配） | [README](components/relay/README.md) |
| [`zone_ctrl`](components/zone_ctrl/) | 温控状态机：温度、目标、模式、开关、**回差**、手动接管的**唯一真源** | [README](components/zone_ctrl/README.md) |
| [`scheduler`](components/scheduler/) | 定时任务（到点开关整机）+ SNTP 网络对时 | [README](components/scheduler/README.md) |
| [`wifi_prov`](components/wifi_prov/) | WiFi 连接与配网：SoftAP 网页 + 断网兜底热点 + 本地模式 | [README](components/wifi_prov/README.md) |
| [`web_server`](components/web_server/) | HTTP 服务：13 个页面 / 41 条路由 / 登录门禁 / **本地 OTA** | [README](components/web_server/README.md) |
| [`aliyun_mqtt`](components/aliyun_mqtt/) | 阿里云 MQTT 接入：PSA-HMAC 签名、TLS、凭据 NVS 存取 | [README](components/aliyun_mqtt/README.md) |
| [`aliyun_thing`](components/aliyun_thing/) | 物模型映射：`zone_ctrl` / `scheduler` ⇄ ALINK JSON | [README](components/aliyun_thing/README.md) |
| [`device_id`](components/device_id/) | 设备编号（NVS 只读），决定热点名后缀与 OLED 显示 | [README](components/device_id/README.md) |
| [`factory_reset`](components/factory_reset/) | 长按 BOOT 键 → 网页确认 → 恢复出厂 / 恢复初始口令 | [README](components/factory_reset/README.md) |

**组件索引与依赖关系图** → [`components/README.md`](components/README.md)

### 温控判据与回差

**整机只有一个目标温度**，六路共用（与云端物模型同语义）。每路按自己的实测值独立判定：

| 模式 | 物模型 `mode` | 允许加热？ | 默认回差 |
|---|---|---|---|
| 自动 | 0 | ✅ | 1.0℃ |
| 制冷 | 2 | ❌ 设备只能加热 | — |
| 制热 | 3 | ✅ | 0.5℃ |
| 通风 | 4 | ❌ | — |
| 节能 | 5 | ✅ | 2.0℃ |

判据（带回差）：低于「目标温度 − 模式回差」才开始加热，加热到目标温度才停止，
两者之间保持上次状态。回差可在网页「模式回差」页或小程序对应页按 0.1℃ 调（0~10℃）。

例：目标 27℃、自动、回差 1℃ → 低于 26℃ 升温，到 27℃ 断开，掉回 26℃ 再升温。

**手动接管**：调试页可逐路强制开 / 强制关。接管期间该路不受温度判定、模式、
整机总开关控制；整机关机后仍保持吸合。「关→开」跳变会自动清掉全部手动接管。
手动状态**不写 NVS**，重启后自动回到温控逻辑，避免加热器被永久强制打开。

### 阿里云接入

设备连阿里云物联网平台，每 5 秒把所有属性打包成**一条** ALINK JSON 上报
（不要一个属性一条，云端对单设备上报有频率限制），并订阅下行做远程控制。

| 项 | 值 |
|---|---|
| 服务器 | `iot-06z00ib7yk3zhca.mqtt.iothub.aliyuncs.com`，8883 / `securemode=2`（TLS） |
| 设备身份 | ProductKey / DeviceName / DeviceSecret 三元组 |
| 签名 | `HMAC-SHA256(deviceSecret, 签名原文)` 的小写 hex，**timestamp 参与签名**，每次重连重算 |

物模型可写 `targetTemp` / `powerSwitch` / `mode` / `maxTarget` / `enabledMask` /
`hystAuto` / `hystHeat` / `hystEco` / `manual1~6` / `schedule` / `authPwd`，
只读 `temp1~6` / `heater1~6` / `authOk` / `authSeq`。

**云端认证**：小程序不经过设备网页，网页的会话登录对它无效 —— 拿到 RAM AK 的人
就能直接改目标温度，等于把加热器交出去。所以小程序登录时下发**设备管理口令的 SHA-256**
作 `authPwd`，设备跟 NVS 里同一个哈希比对：一致放行、不一致整条报文拒绝。
哈希**绝不上报**，回读值是 `"<随机串>:ok"` / `"<随机串>:fail"`。

**定时表双向同步**：网页改定时 → 下一轮 5 秒上报带到云端；云端改定时 → 设备整表覆盖，
**一条不合法整批拒绝**（宁可云端显示「设置失败」重发，也不一半生效）。

### 固件 OTA（本地网页升级）

- 走 ESP-IDF `app_update` 组件：`ota_0` / `ota_1` **双 4MB app 分区**，
  写另一个分区 → 校验镜像 → 切启动分区 → 延时复位。
- `app_main` 第一句是 `esp_ota_mark_app_valid_cancel_rollback()` ——
  新固件起来了就告诉 bootloader「我活了」，别回滚。放这么前面是因为放后面的话
  `app_main` 之前就崩掉的话没人喊，bootloader 会认定新固件不行。
- 上传期间**不能断电**：写一半断电不会变砖（当前分区还在、启动分区没改），但这次升级白做。
- OTA 只能换 app 分区，**换不了分区表**。

### 产线预置

`tools/production/provision.sh` 按台账 CSV，把「设备编号 + 阿里云三元组」写进设备 NVS 分区：

```bash
./tools/production/provision.sh -f devices.csv -n 01            # 烧编号 01 那一台
./tools/production/provision.sh -f devices.csv -n 01 -p /dev/ttyUSB1   # 指定串口
```

编号 1~8 位纯数字（保留前导零 `01`），写在 NVS `mzt_dev/num`，**固件侧只读**。
它决定热点名（`multi-zone-thermo-01`）与 OLED 上的 `#01`，**不参与阿里云签名**。
恢复出厂**不擦**它 —— 那是设备身份。

副作用：整个 NVS 分区被覆盖，WiFi 凭据 / 定时任务 / 目标温度 / 回差 / 启用温区 /
云端门禁全部清掉。详见 [`tools/production/README.md`](tools/production/README.md)。

### 配置项与分区表

`main/Kconfig.projbuild`（`idf idf.py -C multi_zone_thermo menuconfig`）：

| 配置 | 默认值 | 说明 |
|------|--------|------|
| `MZT_ALIYUN_BROKER` | `iot-06z00ib7yk3zhca.mqtt.iothub.aliyuncs.com` | broker 地址 |
| `MZT_ALIYUN_PORT` | `8883` | 端口，明文 1883 / TLS 8883 |
| `MZT_ALIYUN_SECUREMODE` | `2` | `2` = TLS 直连，`3` = 明文 TCP。写进 clientId 并参与签名，必须与实际连接方式一致 |
| `MZT_ALIYUN_USE_TLS` | `1` | `1` = 用 `mqtts://` 并校验服务器证书 |
| `MZT_RELAY_GPIOS` | `13,14,27,17,18,19` | 继电器引脚，顺序与温度通道一致 |
| `MZT_RELAY_ACTIVE_LOW` | `n` | 勾上 = 低电平吸合。本项目实测为**高电平触发** |

**阿里云三元组不进 `sdkconfig`**（那是入库的共享配置）。两条路：编译期写进
`main/aliyun_key.h`（已 gitignore，但文件必须存在否则编译失败），或在设备网页
「阿里云接入」页录入并存进 NVS。仓库里永远不会出现密钥。

```
nvs,      data, nvs,     0x9000,   0x6000,
phy_init, data, phy,     0xf000,   0x1000,
otadata,  data, ota,     0x10000,  0x2000,
ota_0,    app,  ota_0,   0x20000,  0x400000,   # 4 MiB
ota_1,    app,  ota_1,   0x420000, 0x400000,   # 4 MiB
storage,  data, spiffs,  0x820000, 0x7E0000,   # 7.875 MiB
```

**分区表一旦量产不可改** —— OTA 换不了分区表，老设备改分区表只能拆回来串口重烧。

### 编译与烧录

```bash
# 交互式终端
idf idf.py -C multi_zone_thermo build
idf idf.py -C multi_zone_thermo flash
idf idf.py -C multi_zone_thermo monitor

# 非交互 shell（Claude Code / 脚本）
. ~/esp/esp-idf/export.sh >/dev/null 2>&1
idf.py -C multi_zone_thermo build
```

板子插在 Windows 上，WSL 里看不到 USB，需要先 `usbipd` 透传（见 `.claude/plugins/esp32/`
的 `esp32:uart` 技能）。串口是独占资源：`monitor` 会占着端口，烧录前先
`tmux kill-session -t esp32-monitor`。改了 `sdkconfig` 后建议 `fullclean` 再重编。
烧录成功的判据是日志里的 **`Hash of data verified.`**。

### 已知限制

- **设备只能加热**：制冷 / 通风模式收到也不动作。
- **整机只有一个目标温度**：六路共用，不是每路各自一个。
- **上拉电阻按 10kΩ 假定**：`PULLUP_OHMS` 待实测校准，阻值不对温度会整体偏差。
- **GPIO5 是 strapping 脚**：SHT4x 模块的 10k 上拉在复位瞬间会拉高它，
  表现为「跑不起来 / 进下载模式」。可换 GPIO6 / 7。
- **必须用 ADC1**（ADC2 与 WiFi 射频共用）；**GPIO34~39 不能当继电器**。
- **继电器有效电平随模块而变**：换模块要在 menuconfig 里把 `MZT_RELAY_ACTIVE_LOW` 勾上。
- **ESP32 经典款只有一颗射频**：AP 与 STA 共用，扫描 WiFi 时热点发不出信标，
  连着热点的客户端可能掉线 —— 所以扫描一次只扫一轮。
- **温度有约 7 秒滞后**（EMA 时间常数 6.7 秒），改目标后加热启动会晚几秒 —— 有意为之。
- **无效温度上报 `-99` 哨兵**：阿里云控制台里的温度曲线会出现 −99 尖峰，需要在展示层过滤。
- **定时依赖网络对时**：ESP32 没有 RTC，时间全靠 SNTP（北京时间）；
  没对上时间前定时任务一律不执行；定时到点关机后不会自己开机。
- **初始密码 `123456` 是公开的**：拿到设备 IP 就能登录并操作加热器，
  直到用户在「设置 → 管理密码」改掉。页面会一直提醒，但挡不住不读提示的人。
- **改完密码忘了**：有物理兜底 —— 开机后长按 BOOT 键 8 秒，网页任何页面
  （包括登录页）都会弹出确认框。但这条通道要有人在设备旁边按那一下：
  人不在现场就只剩 `idf.py erase-flash`，而那会把 WiFi 配置、阿里云三元组、
  定时任务、口令全擦掉。
- **备用热点与本地模式热点都是开放网络**，管理密码是唯一的门禁。
- **网页是明文 HTTP**：会话 Cookie 与口令在局域网里是明文传输。
  局域网的威胁模型下可接受；要上公网得给 httpd 配自签证书。
- **flash 加密 / Secure Boot 还没开**：`sdkconfig` 里
  `CONFIG_SECURE_FLASH_ENC_ENABLED`、`CONFIG_SECURE_BOOT`、`CONFIG_NVS_ENCRYPTION` 都是关的，
  拆机读 flash 能拿到 WiFi 密码与设备三元组（明文存 NVS）。**量产前必须开**。
- **小程序把阿里云 AK/SK 打进了客户端包**：小程序包可被反编译，等于把这组密钥公开了。
  根治要把签名移到服务端（云函数或自有域名代理）。设备端的云端门禁能挡住「只拿到 AK」的人。
- **改完页面 HTML 必须跑 `python3 tools/check_page_js.py`**：页面 JS 是 C 字符串拼的，
  编译器不查 JS 语法，错了运行时报 SyntaxError，而服务端日志里连请求都没有。

---

## 3D 外壳设计

白色 3D 打印外壳：顶部露出 OLED 与 SHT4x 模块，底部是「加热器 1~6」接线端子。


![3D外壳-T](docs/assets/hardware/3D外壳-T.png)
![3D外壳-B](docs/assets/hardware/3D外壳-B.png)
![3D外壳预览](docs/assets/hardware/3D外壳预览.png)

---

## 致谢

- 感谢嘉立创的 PCB 免费打样
- 感谢嘉立创的 3D 外壳免费打样
- 感谢 Espressif 的 ESP-IDF 与组件库
