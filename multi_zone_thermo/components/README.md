# components —— 组件索引

本目录下每个子目录是一个独立的 ESP-IDF 组件（自带 `CMakeLists.txt` 与 `include/`），互不共享状态，只通过头文件对外暴露接口。

| 组件 | 一句话职责 | 详细文档 |
|------|------|------|
| [`temp_sensors/`](temp_sensors/) | 6 路 NTC 温度采集（ADC1），逐路切换真实采样/模拟值 | [README](temp_sensors/README.md) |
| [`relay/`](relay/) | 6 路加热继电器 GPIO 输出，高/低电平触发可配 | [README](relay/README.md) |
| [`zone_ctrl/`](zone_ctrl/) | 温控状态机：温度 / 目标 / 模式 / 开关的**唯一真源** | [README](zone_ctrl/README.md) |
| [`scheduler/`](scheduler/) | 定时任务（到点开关整机）+ SNTP 网络对时 | [README](scheduler/README.md) |
| [`wifi_prov/`](wifi_prov/) | WiFi 连接与配网（BLE + SoftAP 网页），含断网兜底热点 | [README](wifi_prov/README.md) |
| [`web_server/`](web_server/) | HTTP 服务：仪表盘 / 温控卡片 / 配网页 / captive portal | [README](web_server/README.md) |
| [`bemfa_mqtt/`](bemfa_mqtt/) | 巴法云 MQTT 接入（上报 + 收下行指令） | [README](bemfa_mqtt/README.md) |
| [`bemfa_timer/`](bemfa_timer/) | 巴法云定时表同步（网页与 APP 两端定时一致） | [README](bemfa_timer/README.md) |

## 依赖关系

```
                    ┌──────────────┐
                    │    main      │  入口：任务划分 / OLED / 巴法云协议
                    └──────┬───────┘
           ┌───────────┬───┴───────┬────────────┬─────────────┐
           ▼           ▼           ▼            ▼             ▼
      temp_sensors  relay     zone_ctrl    wifi_prov      bemfa_mqtt
           │                       │           │
           │                       ▼           │
           │                     relay         │
           │                       ▲           │
           │                       │           ▼
           │                  scheduler ◄─────┘（联网后 SNTP 对时）
           │                       │
           └───────────────────────┼───────────► web_server
                            （只读 zone_ctrl 的状态）
                                   │
                                   └──► bemfa_timer ──► scheduler
                                        （云端定时表 ↔ 本地任务表）
```

- **依赖方向单一**：外层依赖内层，核心逻辑（`zone_ctrl`）不依赖任何框架组件。
- **数据只存一份**：温度、目标温度、加热状态、模式、开关全部在 `zone_ctrl`；
  `web_server` 与 `bemfa_mqtt` 只读它、下发时再调用它的 setter，不各存一份。
- **副作用在边缘**：WiFi、MQTT、HTTP、GPIO 这些 I/O 都在外层组件里，
  `zone_ctrl` 内部只做判定并调 `relay`。
- **`scheduler` 依赖 `zone_ctrl`**：定时到点时调 `zone_ctrl_set_power()` 开关整机，
  不自己碰继电器 —— 手动接管状态也在 `zone_ctrl` 里，绕过它会被温控判定覆盖掉。
- **`bemfa_timer` 夹在 `web_server` 与 `scheduler` 之间**：网页的定时增删改都走它，
  由它先改云端再改本地 `scheduler` 的任务表，保证网页与巴法云 APP 两端的定时一致。

## 约定

- 组件注册写在各自的 `CMakeLists.txt`（`idf_component_register`），不要塞进 `main/`。
- 每个组件的 `include/` 里的头文件是它的**唯一对外契约**，公共函数都要有 doxygen 注释。
- 组件之间只通过头文件互相调用，不跨目录 include 对方的 `.c`。
