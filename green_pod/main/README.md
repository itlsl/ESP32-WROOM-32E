# main —— 程序入口

固件的装配层：初始化硬件与服务、跑主循环、画 OLED、驱动本地终端接入。

业务逻辑不在这里，逻辑都在 `components/` 里。这一层只做**编排**。

## 做了什么

| 职责 | 在哪 |
|------|------|
| 初始化 OLED / 温度传感器 / 温控 / 定时 / 终端协议 / WiFi / HTTP | `app_main()` |
| 主循环：周期采样、温控判定、OLED 重画、温区轮播、终端上报 | `app_main()` 的 `while (1)` |
| OLED 版面绘制 | `oled_draw()` |
| WiFi 状态回调 → SNTP 对时 | `on_wifi_state()` |

协议的下行解析在 `components/tcp_thing`，主循环只负责周期调用上报。

## 初始化顺序（不能乱）

```
OLED → temp_sensors → zone_ctrl(含 relay) → scheduler → tcp_thing → WiFi → HTTP 服务
```

**HTTP 必须最后起，而且不能等 WiFi**：配网模式下手机正是靠 `10.10.10.10`
打开配网页面的，那时还连不上路由器。

**终端接入不等待网络**：`tcp_thing_start()` 只是把客户端任务拉起来，
任务自己等 STA 拿到 IP 再连。没有 IP 时它一直等，不会空转重连。

## 周期任务

| 任务 | 周期 | 常量 |
|------|------|------|
| 采样 + 温控判定 | 2 秒 | `SENSOR_SAMPLE_INTERVAL_MS` |
| OLED 重画 | 1 秒 | `OLED_REFRESH_INTERVAL_MS` |
| 温区轮播（切到下一个**启用**的路并定格其温度） | 5 秒 | `OLED_ZONE_ROTATE_MS` |
| 终端状态上报（全部状态一条 JSON） | 5 秒 | `TCP_REPORT_INTERVAL_MS` |

主循环本身不是 FreeRTOS 任务，`app_main` 就是一个永不返回的循环 + `vTaskDelay`。

## OLED 版面

128×64 分 5 行 3 列：

```
┌────────────────┬──────────────────────┐
│ WiFi 名        │ IP 地址              │  行 1
├────────────────┼──────────────────────┤
│  SET 目标温度  │  Z1 实测温度（大字） │  行 2~4
│                │      ● 加热指示      │
├────────┬───────┼──────────────────────┤
│ TCP    │ HTTP  │  1 2 3 4 5 6 加热方块 │  行 5
└────────┴───────┴──────────────────────┘
```

- 实测温度**每 5 秒轮播到下一个启用的温室并定格**，5 秒内屏幕不变，方便看清数字。
  只在启用的路里绕圈，停用的直接跳过（`next_enabled_zone()`）。
- 底行的方块黑底反白 = 该路正在加热；**只画启用的路**，位置仍按原编号固定，编号与接线不错位。
- 一路都没启用时：温区号与温度位都显示 `--`，底行不画方块，`zone_ctrl` 不吸合任何继电器。
- IP 位置取 `wifi_prov_get_ip()`：联网时是 STA 地址，热点开着（配网 / 断网备用热点 / 本地模式）时是
  SoftAP 地址 `10.10.10.10`，都没开时显示 `--`（断网后等备用热点的那 10 秒就是它）。
- u8g2 内置字体没有 `°` 字形，用小圆圈 + 字母 C 代替。
- 底行 `TCP` 字样由 `tcp_thing_is_connected()` 决定显不显示。

## 终端接入的启动时机

```
app_main()
  └─ tcp_thing_start()
       └─ tcp_client 任务
            ├─ 等 STA 拿到 IP（没 IP就一直等）
            ├─ 连终端（失败就 1→2→4…30 秒退避重连）
            ├─ 连上 → 发 hello
            └─ 读帧 → cmd → 写 zone_ctrl / scheduler → 回 cmd_result
```

**本地模式**（只开热点、不连路由器）下 STA 拿不到 IP，任务一直等着不连终端；
切回联网后它自己连上 —— 这条路径不需要额外的开关逻辑。

连接参数来自 Kconfig：终端 IP、端口、接入密钥、设备 ID 前缀。
详见 `../README.md` 的「本地终端（RK3562）接入」一节。

## 网络对时与定时

`on_wifi_state()` 拿到 IP 后调 `scheduler_time_start()` 发起 SNTP 对时（北京时间）。
设备本身没有 RTC，时间全靠网络 —— **没对上时间之前定时任务不执行**。

定时到点时 `scheduler` 调 `zone_ctrl_set_power()` 开关整机，
下一次周期上报把新状态带到终端。细节见 `components/scheduler/README.md`。

## 状态同步

目标温度、模式、总开关的唯一真源在 `zone_ctrl`，所以「终端改 → 网页/OLED 显示」
天生就是通的（网页 4 秒轮询 `/api/status`，OLED 每秒重画，都直接读 `zone_ctrl`）。

反过来的「网页改 → 终端」靠周期上报：每 5 秒把全部状态打包成一条 JSON 发出去，
终端收到最新的 `targetTemp` / `powerSwitch` / `mode` 等，显示随之更新。

终端下发指令时，`tcp_thing` 写回 `zone_ctrl`，并用**同一个 id** 回一条 `cmd_result`，
终端才知道设置已生效。

## 配置存哪儿

| 项 | 位置 | 掉电后 |
|----|------|--------|
| 目标温度 | `zone_ctrl` 的 `s_target` + **NVS**（`mzt_ctrl`/`state`） | 恢复上次设定 |
| 目标温度上限 | `zone_ctrl` 的 `s_max_target` + **NVS** | 恢复上次设定 |
| 模式 | `zone_ctrl` 的 `s_mode` + **NVS** | 恢复上次设定 |
| 总开关 | `zone_ctrl` 的 `s_power` + **NVS** | 恢复上次设定 |
| 启用的温室掩码 | `zone_ctrl` 的 `s_enabled` + **NVS**（`mzt_ctrl`/`zones`） | 恢复上次勾选 |
| 定时任务 | `scheduler` 的 `s_tasks[8]` + **NVS**（`mzt_sched`/`tasks`） | 恢复上次设定 |
| WiFi 凭据 | **NVS**（`mzt_wifi`/`cred`，在 `wifi_prov` 里） | 保留 |
| 各路实测温度/加热状态 | `zone_ctrl` 的 `s_zone[6]` | 重新采样 |

温控设定项在 setter 里立刻落盘，设备重启后从 NVS 恢复；没有历史记录时用默认值
25℃/自动/开机。

实测温度**小于等于** `ZONE_TEMP_INVALID`（-50℃）表示读数无效 —— 传感器没接好或采样失败。
无效值不参与加热判定（该路不吸合继电器），上报时也写成哨兵值（终端保留上一次读数），
屏幕显示 `--`。

## 依赖

`esp_driver_i2c` / `u8g2` / `esp_http_client` / `wifi_prov` / `web_server` /
`tcp_thing` / `temp_sensors` / `zone_ctrl` / `scheduler`。

## 关键约束

- **主循环任务栈只有 3.5KB**（`CONFIG_ESP_MAIN_TASK_STACK_SIZE=3584`），
  不要在 `app_main` 调用链上放 KB 级栈缓冲，会栈溢出（表现为后续 malloc 时 panic）。
- **`app_main` 不做耗时操作**：耗时的事都交给组件内部的 FreeRTOS 任务。
- **OLED 走 u8g2 的字节层回调**：设备初始化、组包、发送三步由
  `u8x8_byte_i2c_cb()` 代劳，帧缓冲按 u8g2 的分块协议多次 SEND 拼起来。
- **上报用的状态帧在 `tcp_thing` 里拼好再发**，主循环不直接碰 JSON ——
  协议细节集中在一个组件里，改协议不用动 `main/`。

## 相关文件

| 文件 | 内容 |
|------|------|
| `green_pod.c` | 本目录的全部实现 |
| `Kconfig.projbuild` | 菜单配置（终端 IP/端口/密钥/设备 ID 前缀、继电器引脚与有效电平） |
| `idf_component.yml` | 组件依赖（u8g2 走 git 源，network_provisioning / cjson 走 registry） |
