# main —— 程序入口

固件的装配层：初始化硬件与服务、跑主循环、画 OLED、解析巴法云下行协议。

业务逻辑不在这里，逻辑都在 `components/` 里。这一层只做**编排**。

## 做了什么

| 职责 | 在哪 |
|------|------|
| 初始化 OLED / 温度传感器 / 温控 / 定时 / WiFi / HTTP | `app_main()` |
| 主循环：周期采样、温控判定、OLED 重画、温区轮播、巴法云上报 | `app_main()` 的 `while (1)` |
| OLED 版面绘制 | `oled_draw()` |
| 巴法云 010 报文解析 | `on_bemfa_command()` |
| 目标温度回传巴法云 | `sync_state_to_cloud()` |
| WiFi 状态回调 → 启动 MQTT + SNTP 对时 | `on_wifi_state()` |

## 初始化顺序（不能乱）

```
OLED → temp_sensors → zone_ctrl(含 relay) → scheduler → WiFi → HTTP 服务
```

**HTTP 必须最后起，而且不能等 WiFi**：配网模式下手机正是靠 `192.168.4.1`
打开配网页面的，那时还连不上路由器。

## 周期任务

| 任务 | 周期 | 常量 |
|------|------|------|
| 采样 + 温控判定 | 2 秒 | `SENSOR_SAMPLE_INTERVAL_MS` |
| OLED 重画 | 1 秒 | `OLED_REFRESH_INTERVAL_MS` |
| 温区轮播（切到下一路并定格其温度） | 5 秒 | `OLED_ZONE_ROTATE_MS` |
| 巴法云上报 6 路温度 | 10 秒 | `MQTT_REPORT_INTERVAL_MS` |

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
│ MQTT   │ HTTP  │  1 2 3 4 5 6 加热方块 │  行 5
└────────┴───────┴──────────────────────┘
```

- 实测温度**每 5 秒轮播到下一路并定格**，5 秒内屏幕不变，方便看清数字。
- 底行的方块黑底反白 = 该路正在加热。
- u8g2 内置字体没有 `°` 字形，用小圆圈 + 字母 C 代替。

## 巴法云下行协议

`on_bemfa_command()` 解析 `on#模式#温度` / `off`：

- `off` → 整机停止加热。
- `on#<模式>#<温度>` → 开机 + 设模式 + 设目标温度。
- **温度为 0 视为「未设定」**：APP 的温度初值是 0，直接采纳会把网页设的温度清零；
  这时强制补发一次当前状态纠正 APP 显示。
- **温度超过上限时按上限执行并回写**：APP 的 `+` 没有上限概念，
  `zone_ctrl_set_target()` 会截到设置页里的「最高温度」；此时把 `s_cloud_target`
  记成 APP 发来的**原值**，下一轮 `sync_state_to_cloud()` 发现不一致，
  主动发 `on#模式#上限值` 纠正 APP 显示。
- 下行原文会打进日志（`巴法云下发: [原文]`）——APP 的报文格式只能靠抓包确认。

模式码 `0` 自动 / `2` 制冷 / `3` 制热 / `4` 通风 / `5` 节能，
但设备只能加热，所以只有自动与制热会让继电器动作（判定在 `zone_ctrl`）。

## 网络对时与定时

`on_wifi_state()` 拿到 IP 后调 `scheduler_time_start()` 发起 SNTP 对时（北京时间）。
设备本身没有 RTC，时间全靠网络 —— **没对上时间之前定时任务不执行**。

定时到点时 `scheduler` 调 `zone_ctrl_set_power()` 开关整机，
整机状态随后由 `sync_state_to_cloud()` 同步到巴法云，APP 上的开关跟着变。
细节见 `components/scheduler/README.md`。

## 整机状态的双向同步

目标温度、模式、总开关的唯一真源在 `zone_ctrl`，所以「APP 改 → 网页/OLED 显示」
天生就是通的（网页 4 秒轮询 `/api/status`，OLED 每秒重画，都直接读 `zone_ctrl`）。

反过来的「网页改 → APP 显示」需要设备主动回传，`sync_state_to_cloud()` 负责：

- 主循环每秒比对一次当前状态与「云端已知的值」，不一致才发；
- 报文用 APP 自己下发的那套格式：开机 `on#<模式>#<目标温度>`、
  关机 `off#<模式>#<目标温度>`，发到 `<010主题>/up`；
- **不能用 `t1=设定温度` 这种写法**：巴法云是把整条数据覆盖存下来的，
  只报一个字段会把开关和模式一起抹掉，APP 上的温控器就显示成「关闭」了；
- **关机也必须带模式和温度**：只发 `off` 会把云端存的设定温度一起抹掉，
  APP 上就变成 0℃（这就是「网页关机 → APP 再开机 → 温度变 0」的成因）；
- 收到 `on#模式#0`（温度未设定）时不采纳这个 0，而是强制补发一次当前状态，
  把 APP 上的显示纠正回来；
- 未连上云时**不更新**记录，连上后自动补发；设备重启后首次连上也会补发一次；
- 收到 APP 指令时同步更新该记录，**不回传同一个值**，避免回声。

## 配置存哪儿

| 项 | 位置 | 掉电后 |
|----|------|--------|
| 目标温度 | `zone_ctrl` 的 `s_target` + **NVS**（`mzt_ctrl`/`state`） | 恢复上次设定 |
| 目标温度上限 | `zone_ctrl` 的 `s_max_target` + **NVS** | 恢复上次设定 |
| 模式 | `zone_ctrl` 的 `s_mode` + **NVS** | 恢复上次设定 |
| 总开关 | `zone_ctrl` 的 `s_power` + **NVS** | 恢复上次设定 |
| 各路实测温度/加热状态 | `zone_ctrl` 的 `s_zone[6]` | 重新采样 |

实测温度为 `-99`（`TEMP_SENSOR_INVALID`）表示读数无效 —— 传感器没接好或采样失败。
无效值不参与加热判定（该路不吸合继电器），也不往巴法云上报，屏幕显示 `--`。
| 定时任务 | `scheduler` 的 `s_tasks[8]` + **NVS**（`mzt_sched`/`tasks`） | 恢复上次设定 |
| WiFi 凭据 | **NVS**（`mzt_wifi`/`cred`，在 `wifi_prov` 里） | 保留 |

温控设定项在 setter 里立刻落盘，设备重启后从 NVS 恢复；没有历史记录时用默认值
25℃/自动/开机。

## 依赖

`esp_driver_i2c` / `u8g2` / `esp_http_client` / `wifi_prov` / `web_server` /
`bemfa_mqtt` / `temp_sensors` / `zone_ctrl` / `scheduler`。

## 关键约束

- **`bemfa_key.h` 是本地私有文件，不入库**（已在 `.gitignore`）。
  它只提供 `BEMFA_CLIENT_ID`（巴法云私钥）。文件缺失会编译失败
  `bemfa_key.h: No such file or directory`。
- **`app_main` 不做耗时操作**：耗时的事都交给组件内部的 FreeRTOS 任务。
- **OLED 走 u8g2 的字节层回调**：设备初始化、组包、发送三步由
  `u8x8_byte_i2c_cb()` 代劳，帧缓冲按 u8g2 的分块协议多次 SEND 拼起来。

## 相关文件

| 文件 | 内容 |
|------|------|
| `multi_zone_thermo.c` | 本目录的全部实现 |
| `Kconfig.projbuild` | 菜单配置（巴法云主题、继电器引脚与有效电平） |
| `idf_component.yml` | 组件依赖（u8g2 走 git 源，network_provisioning / mqtt 走 registry） |
| `bemfa_key.h` | 巴法云私钥，**不入库** |
