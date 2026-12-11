# main —— 程序入口

固件的装配层：初始化硬件与服务、跑主循环、画 OLED、驱动云端接入。

业务逻辑不在这里，逻辑都在 `components/` 里。这一层只做**编排**。

## 做了什么

| 职责 | 在哪 |
|------|------|
| 初始化 OLED / 温度传感器 / 环境温湿度 / 温控 / 定时 / WiFi / HTTP | `app_main()` |
| 主循环：周期采样、温控判定、OLED 重画、温区轮播、云端上报 | `app_main()` 的 `while (1)` |
| OLED 版面绘制 | `oled_draw()` |
| WiFi 状态回调 → SNTP 对时 | `on_wifi_state()` |
| 等校时完成后启动阿里云接入、灌入编译期三元组 | `app_main()` 主循环 |
| 维持云端连接（断线重签重建） | `aliyun_mqtt_ensure_connected()` |

物模型的下行解析在 `components/aliyun_thing`，主循环只负责周期调用上报。

## 初始化顺序（不能乱）

```
OLED → temp_sensors → sht4x → zone_ctrl(含 relay) → scheduler → aliyun_thing → device_id → WiFi → HTTP 服务 → llm → agent → task
```

**`device_id_init()` 必须在 WiFi 之前**：配网热点名带设备编号后缀，编号要先读出来。

**HTTP 必须最后起，而且不能等 WiFi**：配网模式下手机正是靠 `10.10.10.10`
打开配网页面的，那时还连不上路由器。

**`llm_init()` 在 HTTP 之后**：它只做本地准备（读 NVS、装 TLS 信任锚并自检），不联网，
放最后是为了让「信任锚解析」发生在堆最空的时候 —— mbedTLS 的 PSA 密钥库是
第一次导入证书时一次性申请一整块连续内存，之后不释放。
`agent_init()` 紧跟其后（建会话任务，栈 14336，钉 APP_CPU）。
`task_init()` 最后：读 NVS 恢复任务表，起每秒一次的调度任务（栈 4096，优先级 3）。
任务的时间源与通知回调由 `main` 注入（`task_set_now_cb` / `task_set_notify_cb`）。
启动完成时会打一行 `[内存 启动完成] 堆 / 最大连续块 / 历史最小堆` 作为基线。

**阿里云接入不在初始化阶段启动**：签名里的时间戳取系统时间，没校过时是 1970 年，
broker 会直接拒。主循环检测到 `scheduler_time_valid()` 后才调 `aliyun_mqtt_start()`。

**`sht4x_init()` 失败不能 abort**：传感器没接是正常情况（只是网页显示 `--`），
用 `ESP_ERROR_CHECK` 会让整机陷入重启循环。所以这里只打警告。

## 周期任务

| 任务 | 周期 | 常量 |
|------|------|------|
| 采样 + 温控判定 | 2 秒 | `SENSOR_SAMPLE_INTERVAL_MS` |
| 温度实际采样 + 去抖滤波（`temp_sensors` 组件自带任务，不在主循环里） | 1 秒 | `temp_sensors.c` 的 `SAMPLE_PERIOD_MS` |
| 环境温湿度采样（`sht4x` 组件自带任务，不在主循环里） | 2 秒 | `SHT4X_SAMPLE_INTERVAL_MS` |
| OLED 重画 | 1 秒 | `OLED_REFRESH_INTERVAL_MS` |
| 温区轮播（切到下一个**启用**的路并定格其温度） | 5 秒 | `OLED_ZONE_ROTATE_MS` |
| 阿里云属性上报（全部属性一条 JSON） | 5 秒 | `MQTT_REPORT_INTERVAL_MS` |

主循环本身不是 FreeRTOS 任务，`app_main` 就是一个永不返回的循环 + `vTaskDelay`。

## 看门狗

芯片内置三层看门狗，全部启用：

| 看门狗 | 超时 | 监控对象 |
|--------|------|----------|
| 任务看门狗（`CONFIG_ESP_TASK_WDT_TIMEOUT_S`） | 10 秒 | 主循环任务（`app_main`）+ 两个核的空闲任务 |
| 中断看门狗（`CONFIG_INT_WDT_TIMEOUT_MS`） | 300 毫秒 | 中断处理函数 |
| Bootloader 看门狗 | 9 秒 | 启动阶段 |

主循环任务在进入 `while(1)` 前用 `esp_task_wdt_add(NULL)` 登记，每轮循环开头
`esp_task_wdt_reset()` 喂狗。这样无论卡在死循环还是卡在阻塞调用上（后者 CPU 是空的，
空闲任务照常运行、默认监控抓不到），超过 10 秒都会自动硬件复位。

超时取 10 秒而不是 5 秒：OLED 的 I2C 单次传输超时是 1000ms，一屏重画要走多次传输，
总线挂死时最坏情况要耗掉好几秒，5 秒有误触发风险。

`CONFIG_ESP_TASK_WDT_PANIC=y`：触发时先在串口打印是哪个任务超时以及调用栈，再重启，
方便事后定位卡在哪一行。

`temp_sensors` 与 `sht4x` 自带的采样任务**没有**登记进看门狗，它们卡死不会被自动复位。

## OLED 版面

128×64 分 5 行 3 列：

```
┌────────────────┬──────────────────────┐
│ WiFi 名        │ IP 地址              │  行 1
├────────────────┼──────────────────────┤
│  SET 目标温度  │  Z1 实测温度（大字） │  行 2~4
│                │  ● 加热指示    #01   │
├────────┬───────┼──────────────────────┤
│ MQTT   │ HTTP  │  1 2 3 4 5 6 加热方块 │  行 5
└────────┴───────┴──────────────────────┘
```

- 右上角 `#01` 是**设备编号**（`device_id` 组件，产线烧录进 NVS），位置在加热圆点右侧、
  实测温度大字上方那条空带，8 位编号放不下时自动退到 4x6 小字。编号未烧录时显示 `--`。

- 实测温度**每 5 秒轮播到下一个启用的温室并定格**，5 秒内屏幕不变，方便看清数字。
  只在启用的路里绕圈，停用的直接跳过（`next_enabled_zone()`）。
- 底行的方块黑底反白 = 该路正在加热；**只画启用的路**，位置仍按原编号固定，编号与接线不错位。
- 一路都没启用时：温区号与温度位都显示 `--`，底行不画方块，`zone_ctrl` 不吸合任何继电器。
- IP 位置取 `wifi_prov_get_ip()`：联网时是 STA 地址，热点开着（配网 / 断网备用热点 / 本地模式）时是
  SoftAP 地址 `10.10.10.10`，都没开时显示 `--`（断网后等备用热点的那 10 秒就是它）。
- u8g2 内置字体没有 `°` 字形，用小圆圈 + 字母 C 代替。
- 底行 `MQTT` 字样由 `aliyun_mqtt_is_connected()` 决定显不显示。

## 云端接入的启动时机

```
WiFi 拿到 IP
  └─ scheduler_time_start()  发起 SNTP 对时
       └─ scheduler_time_valid() 为真
            ├─ 读 NVS 三元组；没有则用 main/aliyun_key.h 的编译期值灌进 NVS
            └─ aliyun_mqtt_start()
                 └─ 主循环每秒调 aliyun_mqtt_ensure_connected() 维持连接
```

三元组两层来源：**NVS（网页录入）优先，编译期常量（`aliyun_key.h`）回退**。
`aliyun_key.h` 不入库；量产时不用它，网页录入即可。

## 网络对时与定时

`on_wifi_state()` 拿到 IP 后调 `scheduler_time_start()` 发起 SNTP 对时（北京时间）。
设备本身没有 RTC，时间全靠网络 —— **没对上时间之前定时任务不执行**。

定时到点时 `scheduler` 调 `zone_ctrl_set_power()` 开关整机，
下一次周期上报把新状态带到云端。细节见 `components/scheduler/README.md`。

## 状态同步

目标温度、模式、总开关的唯一真源在 `zone_ctrl`，所以「云端改 → 网页/OLED 显示」
天生就是通的（网页 4 秒轮询 `/api/status`，OLED 每秒重画，都直接读 `zone_ctrl`）。

反过来的「网页改 → 云端」靠周期上报：每 5 秒把全部属性打包成一条 ALINK JSON 发出去，
云端收到最新的 `targetTemp` / `powerSwitch` / `mode` 等，App 显示随之更新。

云端下发 `thing.property.set` 时，`aliyun_thing` 写回 `zone_ctrl` 并用**同一个 id**
回读上报一次，云端才知道设置已生效。

## 配置存哪儿

| 项 | 位置 | 掉电后 |
|----|------|--------|
| 目标温度 | `zone_ctrl` 的 `s_target` + **NVS**（`mzt_ctrl`/`state`） | 恢复上次设定 |
| 目标温度上限 | `zone_ctrl` 的 `s_max_target` + **NVS** | 恢复上次设定 |
| 模式 | `zone_ctrl` 的 `s_mode` + **NVS** | 恢复上次设定 |
| 总开关 | `zone_ctrl` 的 `s_power` + **NVS** | 恢复上次设定 |
| 启用的温室掩码 | `zone_ctrl` 的 `s_enabled` + **NVS**（`mzt_ctrl`/`zones`） | 恢复上次勾选 |
| 定时任务 | `scheduler` 的 `s_tasks[8]` + **NVS**（`mzt_sched`/`tasks`） | 恢复上次设定 |
| 阿里云三元组 | **NVS**（`mzt_aliyun`/`pk`,`dn`,`ds`） | 保留 |
| WiFi 凭据 | **NVS**（`mzt_wifi`/`cred`，在 `wifi_prov` 里） | 保留 |
| 模型配置（API Key / 端点 / 模型名 / 厂商） | **NVS**（`mzt_llm`，在 `llm` 里） | 保留；恢复出厂时清 |
| 任务表 | **NVS**（`mzt_task`，在 `task` 里，一条任务一个 entry） | 保留；恢复出厂时清 |
| 各路实测温度/加热状态 | `zone_ctrl` 的 `s_zone[6]` | 重新采样 |

温控设定项在 setter 里立刻落盘，设备重启后从 NVS 恢复；没有历史记录时用默认值
25℃/自动/开机。

实测温度低于 `ZONE_TEMP_INVALID`（-50℃）表示读数无效 —— 传感器没接好或采样失败。
无效值不参与加热判定（该路不吸合继电器），也**不上报**该通道（云端保留上一次读数），
屏幕显示 `--`。

## 依赖

`esp_driver_i2c` / `u8g2` / `esp_http_client` / `wifi_prov` / `web_server` /
`aliyun_mqtt` / `aliyun_thing` / `temp_sensors` / `zone_ctrl` / `scheduler` / `llm` / `agent` / `task`。

## 关键约束

- **`aliyun_key.h` 是本地私有文件，不入库**（已在 `.gitignore`）。
  它提供 `ALIYUN_PRODUCT_KEY` / `ALIYUN_DEVICE_NAME` / `ALIYUN_DEVICE_SECRET`。
  **文件必须存在**（没有会编译失败），但三项可以留空 —— 此时回退到网页录入的 NVS 值。
  模板见 `aliyun_key.h.template`。
- **主循环任务栈只有 3.5KB**（`CONFIG_ESP_MAIN_TASK_STACK_SIZE=3584`），
  不要在 `app_main` 调用链上放 KB 级栈缓冲，会栈溢出（表现为后续 malloc 时 panic）。
- **`app_main` 不做耗时操作**：耗时的事都交给组件内部的 FreeRTOS 任务。
- **OLED 走 u8g2 的字节层回调**：设备初始化、组包、发送三步由
  `u8x8_byte_i2c_cb()` 代劳，帧缓冲按 u8g2 的分块协议多次 SEND 拼起来。

## 相关文件

| 文件 | 内容 |
|------|------|
| `multi_zone_thermo.c` | 本目录的全部实现 |
| `Kconfig.projbuild` | 菜单配置（阿里云 broker/端口/直连模式、继电器引脚与有效电平） |
| `idf_component.yml` | 组件依赖（u8g2 走 git 源，mqtt / cjson 走 registry） |
| `aliyun_key.h` | 编译期三元组，**不入库** |
| `aliyun_key.h.template` | 三元组模板，入库 |
