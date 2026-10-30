# multi_zone_thermo —— 多路温控固件

6 路 NTC 温度采集 + 6 路加热继电器 + OLED 本地显示 + 局域网网页面板 + 巴法云（Bemfa）MQTT 远程控制。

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
| 定时开关 | 到点自动开关整机温控（每天或指定星期），时间取自网络 SNTP 对时；**网页与巴法云 APP 两端的定时表双向同步** |
| 云端控制 | 巴法云 MQTT：手机 APP 可改模式 / 目标温度 / 开关机，6 路温度分别上报 |
| 自恢复 | 断网自动退避重连；连续断网 30 秒自动开备用热点供重新填凭据 |

温控判据：**当前温度 < 目标温度 → 继电器吸合加热；≥ 目标温度 → 断开**（无回差）。

模式来自巴法云 010 温控器主题：`0` 自动 / `2` 制冷 / `3` 制热 / `4` 通风 / `5` 节能。
设备**只能加热**，所以只有「自动」和「制热」允许加热，其余模式一律停止全部加热。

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

> **当前状态：板子还没做好，没有接入实物传感器，6 路全部走模拟值。**
> 走哪条路径由 `temp_sensors.c` 里的 `SENSOR_REAL_MASK` 逐位决定（当前 `0x00`），
> 每接好一路就把对应位置 1，无需改其他代码。悬空通道若走真实采样，读数是噪声
> （ESP32 悬空输入约 142mV，换算出来是 116℃ 这种荒谬值），会被温控误判成低温去加热。
> 上拉电阻 Rp 暂按 10kΩ 假定，实测后要回来校准。

---

## 3. 目录结构

```
multi_zone_thermo/
├── main/                     入口：任务划分、OLED 绘制、巴法云协议解析、周期上报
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
│   ├── bemfa_mqtt/           巴法云 MQTT 客户端
│   └── bemfa_timer/          巴法云定时表同步（网页 ↔ APP）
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
| [`components/web_server/README.md`](components/web_server/README.md) | 路由表、页面状态机、httpd 限制 |
| [`components/bemfa_mqtt/README.md`](components/bemfa_mqtt/README.md) | 巴法云三条硬规矩、上下行格式 |
| [`components/bemfa_timer/README.md`](components/bemfa_timer/README.md) | 定时同步为什么走 HTTP、同步规则、踩过的坑 |
| [`main/README.md`](main/README.md) | 初始化顺序、周期任务、OLED 版面、协议解析 |

**数据流**：`temp_sensors` 读数 → `zone_ctrl` 判定并驱动 `relay` → `web_server` 与 `bemfa_mqtt` 只读 `zone_ctrl` 的状态。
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

| 页面/接口 | 说明 |
|------|------|
| `/` | 仪表盘：6 个温室的实时温度与加热状态（加热中=红字，已达标=蓝字）、整机目标温度 |
| 温室配置卡片 | 目标温度大字（只读显示）、模式 / 电源 / 状态三栏、整机开关、±1℃ 调温、模式圆钮（自动 / 制热 / 节能） |
| `/settings` | 齿轮按钮进来的设置页：最高温度上限 + 各功能入口 |
| `/debug` | 继电器调试页：每个温室一个开关按钮，手动接管加热继电器 |
| `/timer` | 定时设置页：到点自动开关整机温控（每天或指定星期，时分秒） |
| `/wifi-setup` | 配网页面：扫描附近 WiFi、填密码、连接 |
| `/api/status` | 状态 JSON（温度、加热状态、目标、模式、开关、IP、MQTT 状态、最后一次断线原因、每路手动接管状态） |
| `/api/scan` | 扫描附近热点（**一次只扫一轮**，反复刷新累积列表） |
| `/api/target?value=25` | 设置整机目标温度（-10 ~ 用户设的上限，只取整数），1 秒内同步到巴法云 APP |
| `/api/maxt?value=40` | 设置目标温度上限（0 ~ 100，只取整数），调低时目标温度一起降下来 |
| `/api/mode?mode=0\|3\|5` | 设置模式，只接受 0 自动 / 3 制热 / 5 节能 |
| `/api/power?on=1\|0` | 整机开关，关掉时所有继电器立即断开 |
| `/api/relay?zone=1&state=0` | 手动接管某路继电器（调试用）：zone 1~6，state 0 自动 / 1 强制开 / 2 强制关；zone=0 表示全部路 |
| `/api/timer` | 定时任务列表 + 设备当前时间 + 是否已校时 |
| `/api/timer/add?on=1&hour=8&min=30&sec=0&days=127` | 添加定时：on 1 开机 / 0 关机，days 是星期位掩码（127=每天）。**同时推送到巴法云 APP** |
| `/api/timer/del?index=0` | 删除一条定时（云端与本地一起删） |
| `/api/timer/toggle?index=0&en=1` | 启用 / 停用一条定时（云端与本地一起改） |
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
可以到点自动开关整机温控，
语义与巴法云 APP 的「定时设置」一致。

- **定时内容**：打开设备 / 关闭设备（整机开关，不是单路继电器）。
- **重复设置**：每天，或自定义指定星期（位掩码，bit0=周日）。
- **时间**：时 / 分 / 秒三级，精度 1 秒（检查周期 1 秒，最大误差 1 秒）。
- 最多 8 条，可临时停用、可删除，掉电保存。
- 页面上有「**1 分钟后测试**」按钮，用设备自己的时间算，方便当场验证。

**网页与巴法云 APP 的定时表双向同步**（见 [`components/bemfa_timer/`](components/bemfa_timer/README.md)）：

| 操作 | 结果 | 延迟 |
|------|------|------|
| 网页加定时 | APP 定时列表出现 | 即时（推云端成功即可见） |
| 网页删 / 启停定时 | APP 同步变化 | 即时 |
| APP 加 / 删定时 | 网页同步变化 | ≤ 60 秒（设备轮询云端） |

- 定时表存在**巴法云云端**，APP 直接读写那张表；MQTT 只负责到点下发 `on` / `off`。
  所以同步走的是巴法云的**定时 HTTP 接口**，不是 MQTT。
- 网页加定时时如果外网不通，会先记在本地（列表里标「未同步」），联网后自动补推。
- 删改定时要求云端先成功，云端失败则整个操作失败 —— 避免两边分叉。
- 断网时定时**照样按本地表执行**，联网后自动与云端对齐。

**设备时间来自网络对时（SNTP，北京时间）**：联网后自动校时，
没对上时间之前定时任务不会执行，页面顶部会显示「尚未校时」。
定时触发后整机状态会在 1 秒内同步到巴法云，APP 上的开关跟着变。

---

## 6. 巴法云（Bemfa）对接

| 项 | 值 |
|------|------|
| 服务器 | `mqtt.bemfa.com:9501`（TLS 用 9503） |
| ClientID | 巴法云控制台的**私钥**（在 `main/bemfa_key.h`，不入库） |
| 控制主题 | 010 温控器，主题名在 `CONFIG_MZT_BEMFA_TOPIC` |
| 数据主题 | 6 个 004 传感器，主题名在 `CONFIG_MZT_BEMFA_TOPIC_CH1..CH6` |

### 下行（APP → 设备）

```
on#模式#温度      开机 + 设模式 + 设目标温度
off               关机
```

模式码：`0` 自动 `2` 制冷 `3` 制热 `4` 通风 `5` 节能。温度是**绝对值**（APP 的 ± 按钮改的就是这个字段）。

APP 的 `+` 没有上限概念，可能拖到 100℃。设备侧统一在 `zone_ctrl_set_target()` 截到
设置页里的「最高温度」：超出时按上限加热，并把 APP 发来的原值记进 `s_cloud_target`，
下一轮状态同步会发现云端与设备不一致，主动回写 `on#模式#上限值` 纠正 APP 显示
（APP 上的温度会跳回上限，这是云端协议的固有表现，APP 端无法禁用 `+`）。

### 上行（设备 → 云端）

每 10 秒上报一次，格式 `#温度`（004 传感器类型要求开头的 `#`，否则 APP 显示 0℃）。

### 整机状态双向同步（开关 / 模式 / 目标温度）

目标温度、模式、总开关只有 `zone_ctrl` 一处真源，网页与巴法云两边的显示始终一致：

| 方向 | 机制 | 延迟 |
|------|------|------|
| APP 改 → 网页/OLED 显示 | APP 下行 `on#模式#温度` / `off` 写进 `zone_ctrl`，网页 4 秒轮询 `/api/status` 读它 | ≤ 4 秒 |
| 网页改 → APP 显示 | 设备检测到状态变了，往 010 主题发同款报文（只更新云端展示，不回推订阅者） | ≤ 1 秒 |

上行报文用的就是 APP 下发的那一套格式，云端解析器本来就认识：

| 状态 | 上行报文 |
|------|---------|
| 开机 | `on#<模式>#<目标温度>`（模式 0/2/3/4/5，温度取整） |
| 关机 | `off#<模式>#<目标温度>` |

关机也带模式和温度：只发 `off` 会把云端存的设定温度抹掉，APP 上就变成 0℃。

设备重启后连上云会自动补发一次当前状态，APP 上不会留着重启前的旧值。

> 收到 APP 指令后设备**不再回传同一个值**，避免「下发 → 上报 → 云端再下发」的回声。

### 巴法云的三条硬规矩

1. **ClientID 必须是私钥**，用主题名会被 broker 拒（CONNACK 5 not authorised）。
2. **上报必须用 QoS 0**：broker 对 QoS 1 的 PUBLISH 从不回 PUBACK，客户端会反复重发直到消息过期丢弃。
3. **必须主动订阅主题**：巴法云靠订阅判定「设备在线」。

---

## 7. 配置项

`main/Kconfig.projbuild`（`idf idf.py -C multi_zone_thermo menuconfig`）：

| 配置 | 默认值 | 说明 |
|------|--------|------|
| `MZT_BEMFA_TOPIC` | `5h70D7en6010` | 010 温控器主题（控制 / 在线） |
| `MZT_BEMFA_BROKER` | `mqtt.bemfa.com` | 服务器地址 |
| `MZT_BEMFA_PORT` | `9501` | 端口，TLS 用 9503 |
| `MZT_BEMFA_TOPIC_CH1..CH6` | 见 `sdkconfig` | 6 个温度通道各自的上报主题 |
| `MZT_RELAY_GPIOS` | `13,14,27,17,18,19` | 继电器引脚，顺序与温度通道一致 |
| `MZT_RELAY_ACTIVE_LOW` | `n` | 勾上 = 低电平吸合。本项目实测为**高电平触发** |
| `LWIP_MAX_SOCKETS` | `32` | lwIP socket 上限，默认 10 太小，httpd 一多连接就拒绝新连接 |

私钥不进 `sdkconfig`（那是入库的共享配置），放 `main/bemfa_key.h`：

```c
#define BEMFA_CLIENT_ID "你的私钥"
```

文件已在 `.gitignore` 里，**绝不要提交**。

---

## 8. 已知限制与注意事项

- **6 路当前都是模拟温度**：板子还没做好，没有接入实物传感器，`SENSOR_REAL_MASK` 为 `0x00`，
  6 路走模拟值（基准 22.0 + 1.3×序号 ℃，带漂移和抖动）。
  板子做好、传感器接好后把 `SENSOR_REAL_MASK` 对应位置 1，就切回真实采样。
  **接线期间请保持整机总开关关闭**，避免某路噪声读到低温而误加热。
- **上拉电阻按 10kΩ 假定**：`PULLUP_OHMS` 待实测校准，阻值不对温度会整体偏差。
- **整机只有一个目标温度**：6 路共用，不是每路各自一个（与巴法云 010 温控器主题同语义）。
- **目标温度上限默认 40℃**：设置页可调 0~100℃，网页「+」到上限即置灰；
  巴法云 APP 拖过上限时设备按上限执行，并回写一条报文把 APP 显示纠正回上限。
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
- **巴法云上行仍是一位小数**（`#24.7`），而 OLED 与网页显示整数。
- **`PULLUP_OHMS`（分压上拉）按 10kΩ 假定**，待原理图确认。

---

## 9. 开发记录

架构决策与踩坑记录在仓库根的 `memory/` 里：

- `memory/decisions.md` —— 为什么是现在这个设计
- `memory/gotchas.md` —— 踩过的坑与已知的「行不通的做法」
