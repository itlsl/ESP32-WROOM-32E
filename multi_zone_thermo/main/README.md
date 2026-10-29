# main —— 程序入口

固件的装配层：初始化硬件与服务、跑主循环、画 OLED、解析巴法云下行协议。

业务逻辑不在这里，逻辑都在 `components/` 里。这一层只做**编排**。

## 做了什么

| 职责 | 在哪 |
|------|------|
| 初始化 OLED / 温度传感器 / 温控 / WiFi / HTTP | `app_main()` |
| 主循环：周期采样、温控判定、OLED 重画、温区轮播、巴法云上报 | `app_main()` 的 `while (1)` |
| OLED 版面绘制 | `oled_draw()` |
| 巴法云 010 报文解析 | `on_bemfa_command()` |
| WiFi 状态回调 → 启动 MQTT | `on_wifi_state()` |

## 初始化顺序（不能乱）

```
OLED → temp_sensors → zone_ctrl(含 relay) → WiFi → HTTP 服务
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
- **温度为 0 视为「未设定」**：APP 的温度初值是 0，直接采纳会把网页设的温度清零。

模式码 `0` 自动 / `2` 制冷 / `3` 制热 / `4` 通风 / `5` 节能，
但设备只能加热，所以只有自动与制热会让继电器动作（判定在 `zone_ctrl`）。

## 依赖

`esp_driver_i2c` / `u8g2` / `esp_http_client` / `wifi_prov` / `web_server` /
`bemfa_mqtt` / `temp_sensors` / `zone_ctrl`。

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
