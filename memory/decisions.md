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
