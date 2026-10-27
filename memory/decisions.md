# 决策（git 跟踪，团队共享）

架构决策及其理由。每条一行。

格式：`[YYYY-MM-DD] Decision: <描述> — Reason: <原因>`

<!-- 条目写在下面 -->

[2026-10-26] Decision: 仓库内并存多个独立 ESP-IDF 项目，每个占一个子目录，互不共享构建产物 — Reason: 各项目需要独立的 sdkconfig 与分区表，共享会冲突；`idf.py -C <子目录>` 可分别编译烧录
[2026-10-26] Decision: CLAUDE.md 写单文件，不拆 agent_docs/ 子文档 — Reason: ESP32 技术约定体量小，拆多文件会带来同步成本
[2026-10-26] Decision: 团队记忆只建 decisions.md 与 gotchas.md，不建 patterns/people/session-log — Reason: 精简维护成本，实际高频内容只有决策与踩坑
[2026-10-26] Decision: 不引入 cc-rig 框架，手写 CLAUDE.md — Reason: 保持内容完全可控，不受框架约束
[2026-10-26] Decision: 关闭全局 Serena MCP server，删除项目级 .serena/ — Reason: ESP-IDF 的头文件在 `~/esp/esp-idf/components/` 下不在项目内，缺 compile_commands.json 时 LSP 索引收益有限，而每次会话要 `uvx` 拉起 MCP 有启动开销
[2026-10-26] Decision: `hello_world/build/` 移出版本控制并加入 .gitignore — Reason: 编译产物入库会让每次构建产生噪声 diff（`_flashed.bin`、`idf_py_*_output_*` 日志等）
[2026-10-26] Decision: `CONFIG_ESPTOOLPY_FLASHSIZE` 从 2MB 改为 8MB — Reason: esptool 实测板载 flash 为 8MB（芯片 `a1:4017`）；配 2MB 会导致启动告警 `Detected size(8192k) larger than the size in the binary image header(2048k)` 并限制可用空间
[2026-10-26] Decision: 分区表改为自定义 `hello_world/partitions.csv`，在 app(1MB) 之外加 spiffs 分区填满剩余 6.94MB — Reason: ESP-IDF 不会自动把空闲 flash 变成分区，不显式声明则 8MB 里 6.9MB 完全闲置；spiffs 可存 WiFi 配置、字库、OTA 暂存等文件
[2026-10-26] Decision: 新项目命名为 `multi_zone_thermo`（多路多温区温控），WiFi 远程控温 — Reason: 名称体现「多温区」这一核心形态，英文技术名适合做 ESP-IDF 项目目录名（会出现在 `app_init: Project name`）
[2026-10-26] Decision: OLED 显示采用 u8g2 而非 LVGL 或自写 framebuffer — Reason: u8g2 是专为单色小屏设计的库，内置 6x10/ncenB14 等字体可直接画字符串，资源占用远小于 LVGL；比自写 5x7 字体省事且字体质量可靠
[2026-10-26] Decision: OLED 走 ESP-IDF 官方 `esp_lcd` 组件的 SSD1306 驱动 — Reason: 官方一等公民组件，接口规范；实测初始化与刷屏零报错
[2026-10-26] Decision: WiFi 配网采用「官方 BLE protocomm + 自建 SoftAP 网页」双路径并存 — Reason: 面向最终用户，BLE 走官方协议（Espressif App）最省事，网页路径让没有该 App 的用户用浏览器就能配；两条路径最终都调 `esp_wifi_set_config` 落到同一份凭据，互不冲突
[2026-10-26] Decision: 远程通道同时做 HTTP 与 MQTT（巴法云） — Reason: HTTP 供手机/电脑在局域网直接使用，MQTT 供接云端与自动化平台；巴法云只需主题名作为 ClientID，接入成本低
[2026-10-26] Decision: `multi_zone_thermo` 的 app 分区从 1MB 扩到 3MB — Reason: 开启 BLE(Bluedroid) 协议栈后固件涨到 1.5MB，1MB 分区装不下；后续可切 NimBLE 把固件压回 ~600KB
[2026-10-26] Decision: 连续 5 次连接失败自动回退到配网模式 — Reason: 旧密码过期或路由器改名时，设备不该永久离线；自动退回配网模式让用户能重新配置
[2026-10-26] Decision: 重连退避放到独立的 FreeRTOS 任务，不在事件回调里阻塞 — Reason: 在 `WIFI_EVENT_STA_DISCONNECTED` 回调里 `vTaskDelay` 会卡住整个 esp_event 循环，最长 16 秒
