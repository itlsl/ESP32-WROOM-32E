# components —— 组件索引

本目录下每个子目录是一个独立的 ESP-IDF 组件（自带 `CMakeLists.txt` 与 `include/`），互不共享状态，只通过头文件对外暴露接口。

| 组件 | 一句话职责 | 详细文档 |
|------|------|------|
| [`temp_sensors/`](temp_sensors/) | 6 路 NTC 温度采集（ADC1），逐路切换真实采样/模拟值，自带中位数 + 低通去抖 | [README](temp_sensors/README.md) |
| [`sht4x/`](sht4x/) | SHT4x 环境温湿度采集（I2C1），自采样并缓存最新值 | [README](sht4x/README.md) |
| [`relay/`](relay/) | 6 路加热继电器 GPIO 输出，高/低电平触发可配 | [README](relay/README.md) |
| [`zone_ctrl/`](zone_ctrl/) | 温控状态机：温度 / 目标 / 模式 / 开关的**唯一真源** | [README](zone_ctrl/README.md) |
| [`scheduler/`](scheduler/) | 定时任务（到点开关整机）+ SNTP 网络对时 | [README](scheduler/README.md) |
| [`wifi_prov/`](wifi_prov/) | WiFi 连接与配网（SoftAP 网页），含断网兜底热点 | [README](wifi_prov/README.md) |
| [`web_server/`](web_server/) | HTTP 服务：仪表盘 / 温控卡片 / 配网页 / captive portal | [README](web_server/README.md) |
| [`factory_reset/`](factory_reset/) | 长按 BOOT 键恢复出厂（忘了密码的物理兜底） | [README](factory_reset/README.md) |
| [`aliyun_mqtt/`](aliyun_mqtt/) | 阿里云 MQTT 接入：签名、连接、凭据 NVS 存取 | [README](aliyun_mqtt/README.md) |
| [`aliyun_thing/`](aliyun_thing/) | 物模型映射：`zone_ctrl` / `scheduler` ⇄ ALINK JSON | [README](aliyun_thing/README.md) |
| [`device_id/`](device_id/) | 设备编号（产线烧录进 NVS，固件只读），决定配网热点名后缀 | [README](device_id/README.md) |
| [`llm/`](llm/) | 模型协议层：HTTPS + SSE 流式对话、工具调用、连通性测试（OpenAI 兼容接口） | [README](llm/README.md) |
| [`agent/`](agent/) | 会话编排：system 提示、历史、工具白名单（模型能干什么由它说了算） | [README](agent/README.md) |
| [`task/`](task/) | 任务：定时 / 条件 / 流程三类 + 资源仲裁 + 每秒调度 + NVS 持久化 | [README](task/README.md) |

## 依赖关系

```
                    ┌──────────────┐
                    │    main      │  入口：任务划分 / OLED / 周期上报
                    └──────┬───────┘
           ┌───────────┬───┴───────┬────────────┬──────────────┐
           ▼           ▼           ▼            ▼              ▼
      temp_sensors  relay     zone_ctrl    wifi_prov      aliyun_thing
           │                       │           │              │
           │                       ▼           │              ▼
           │                     relay         │         aliyun_mqtt
           │                       ▲           │         （签名/NVS/连接）
           │                       │           ▼
           │                  scheduler ◄─────┘（联网后 SNTP 对时）
           │                       ▲
           │                       │（定时表整体替换）
           │                       │
           └───────────────────────┼───────────► web_server
                            （只读 zone_ctrl 的状态）
                                   │
                                   ├──► sht4x
                                   │    （只读环境温湿度缓存）
                                   │
                                   ├──► factory_reset ──► wifi_prov
                                   │    （清 WiFi 凭据）    （擦 NVS / 复位）
                                   │
                                   └──► aliyun_thing ──► scheduler
                                        （云端 schedule 属性 ↔ 本地任务表）

                                   ┌──► llm
                                   │    （模型协议：HTTPS + SSE，不懂业务）
                                   │    由 main 初始化，web_server 读写它的配置
                                   │
                                   └──► agent ──► llm
                                        （会话编排 + 工具白名单）
                                        只读 zone_ctrl / scheduler / sht4x 的状态
                                             │
                                             ▼
                                           task
                                        （任务表 + 仲裁 + 每秒调度）
                                        写只走 zone_ctrl，不直连 relay
```

- **依赖方向单一**：外层依赖内层，核心逻辑（`zone_ctrl`）不依赖任何框架组件。
- **数据只存一份**：温度、目标温度、加热状态、模式、开关全部在 `zone_ctrl`；
  `web_server` 与 `aliyun_thing` 只读它、下发时再调用它的 setter，不各存一份。
- **副作用在边缘**：WiFi、MQTT、HTTP、GPIO 这些 I/O 都在外层组件里，
  `zone_ctrl` 内部只做判定并调 `relay`。
- **`scheduler` 依赖 `zone_ctrl`**：定时到点时调 `zone_ctrl_set_power()` 开关整机，
  不自己碰继电器 —— 手动接管状态也在 `zone_ctrl` 里，绕过它会被温控判定覆盖掉。
- **`aliyun_thing` 是缓冲层**：`aliyun_mqtt` 只管连接与收发字节，不认识业务字段；
  它把 `zone_ctrl` / `scheduler` 翻译成 ALINK JSON，再把下发的属性写回去。
  这样换云平台只需替换 `aliyun_*` 两个组件，业务层不动。
- **定时表整体替换**：云端下发的是完整的 `schedule` 数组，`aliyun_thing` 调
  `scheduler_replace_all()` 一次性覆盖；一条不合法就整批拒绝。
- **`sht4x` 只做采集**：`web_server` 读的是它缓存好的值，不会因为网页轮询就去驱动 I2C ——
  一次高精度测量要阻塞 15ms，挂在 httpd handler 上会拖慢所有接口。
- **`factory_reset` 擦的是别人的 NVS**：「恢复出厂设置」是整机级的操作，
  跨组件，所以由它集中列出要擦的键（`mzt_ctrl` / `mzt_sched` / `mzt_wifi`）。
  擦完重启，各组件的 `init()` 自己回默认值 —— 所以不需要给每个组件加 reset 接口。
  管理口令（`mzt_auth`）不在它的擦除表里，那个命名空间归 `web_auth` 管。
  模型配置（`mzt_llm`）同理不在表里：它带 API Key，由 `web_server` 在恢复出厂时
  显式调 `llm_factory_reset()` 清掉。
- **`llm` 不依赖任何业务组件**：它只管协议，不知道什么是温室、什么是继电器。
  问什么、拿到工具调用后干什么，都由上层决定。
- **`agent` 是模型的安全边界**：模型能做什么由 `agent/tools.c` 的白名单决定，
  不在表里的调用连参数都不看就拒绝。
- **`task` 不依赖 `llm` / `agent`**：任务执行跟模型在不在没关系 ——
  模型建完任务就走了，设备自己每秒扫一遍、到点执行、冲突自己仲裁。
  写硬件**只走 `zone_ctrl`**，直连 `relay` 会被温控判定下一秒覆盖掉。

## 约定

- 组件注册写在各自的 `CMakeLists.txt`（`idf_component_register`），不要塞进 `main/`。
- 每个组件的 `include/` 里的头文件是它的**唯一对外契约**，公共函数都要有 doxygen 注释。
- 组件之间只通过头文件互相调用，不跨目录 include 对方的 `.c`。
- **组件不反向依赖 `main/`**：编译期常量（如三元组）由 `main` 读取后通过参数传入组件。
