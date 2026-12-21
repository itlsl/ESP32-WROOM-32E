# ESP32-WROOM-32E

ESP32 嵌入式固件仓库。

## 项目清单

| 项目 | 路径 | 说明 |
|---|---|---|
| **multi_zone_thermo** | [`multi_zone_thermo/`](multi_zone_thermo/) | 多路多温区温控固件 —— 6 路 NTC + 6 路加热继电器 + OLED + 局域网网页 + 阿里云 MQTT，含本地 OTA 与产线批量预置。详见 [项目文档](multi_zone_thermo/README.md) |
| **green_pod** | [`green_pod/`](green_pod/) | 多路多温区温控固件（**不上云**）—— 改用 TCP 连本地终端 RK3562。详见 [项目文档](green_pod/README.md) |

## 配套应用

| 应用 | 路径 | 说明 |
|---|---|---|
| 微信小程序 | [`app/multi_zone_thermo/`](app/multi_zone_thermo/) | 6 路温控的微信小程序，通过阿里云 IoT OpenAPI 远程查看温度与控温。详见 [小程序 README](app/multi_zone_thermo/README.md) |

## 环境

ESP-IDF v6.1 装在 `~/esp/esp-idf`（**不入 git**）。编译、烧录、串口挂载的命令与护栏写在
[`CLAUDE.md`](CLAUDE.md)，硬件操作走项目级插件 `.claude/plugins/esp32/` 的技能：
`esp32:uart` / `esp32:build` / `esp32:flash` / `esp32:monitor` / `esp32:release-uart`。

团队共享知识在 [`memory/`](memory/)：`decisions.md` 记架构决策及理由，
`gotchas.md` 记踩坑与已知问题。本机相关的信息（串口、活动项目）写进不入 git 的 `CLAUDE.local.md`。
