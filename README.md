# ESP32-WROOM-32E

ESP32 嵌入式固件开发仓库。仓库内可并存多个**相互独立**的 ESP-IDF 项目，每个项目自带 CMake 工程结构、`sdkconfig`、分区表和 `build/`，互不共享构建产物。

- 技术栈：ESP-IDF v6.1、C / FreeRTOS / CMake
- 芯片：ESP32-WROOM-32E（经典款，单射频，AP 与 STA 共用）

## 项目清单

| 项目 | 路径 | 说明 |
|------|------|------|
| hello_world | [`hello_world/`](hello_world/) | ESP-IDF 官方模板示例，程序入口 `main/hello_world_main.c` |
| multi_zone_thermo | [`multi_zone_thermo/`](multi_zone_thermo/) | 多路多温区温控固件：6 路 NTC + 6 路加热继电器 + OLED + 局域网网页 + 巴法云 MQTT。详见 [子项目 README](multi_zone_thermo/README.md) |

新增项目：用 `idf idf.py create <name>` 在仓库根初始化，再在上表登记一行。

## 配套应用

| 应用 | 路径 | 说明 |
|------|------|------|
| 微信小程序 | [`app/multi_zone_thermo/`](app/multi_zone_thermo/) | 6 路温控的微信小程序，通过阿里云 IoT OpenAPI 远程查看温度与控温。详见 [小程序 README](app/multi_zone_thermo/README.md) |

## 环境与命令

ESP-IDF 装在 `~/esp/esp-idf`（**不入 git**）。

```bash
# 交互式终端：先激活环境
idf
idf idf.py <命令>

# Claude Code 的非交互 shell / tmux：先 source 导出脚本
. ~/esp/esp-idf/export.sh >/dev/null 2>&1
idf.py -C <项目路径> build
```

常用命令（`-C` 指定项目根，不依赖当前工作目录）：

```bash
idf.py -C <项目> build      # 编译
idf.py -C <项目> flash      # 编译并烧录
idf.py -C <项目> monitor    # 看日志（独占串口，前台阻塞）
idf.py -C <项目> fullclean  # 清干净重编（改了 sdkconfig 后建议执行）
```

串口挂载（板子插在 Windows 上，WSL 默认看不到 USB）、烧录诊断等硬件操作细节，见项目级插件 `.claude/plugins/esp32/` 里的技能：`esp32:uart` / `esp32:build` / `esp32:flash` / `esp32:monitor` / `esp32:release-uart`。

## 仓库约定

- `CLAUDE.md` 是本仓库给 Claude Code 的行为准则与项目说明，**会话中不编辑它**；本机相关的信息（串口路径、活动项目）写进不入 git 的 `CLAUDE.local.md`。
- 团队共享知识放 `memory/`（git 跟踪）：`memory/decisions.md` 记架构决策及理由，`memory/gotchas.md` 记踩坑与已知问题。
- 每个子项目各有一份 `sdkconfig` 与分区表，是**团队共享的项目配置**，提交进 git，不跨项目混用。
- 提交保持小而聚焦，一个提交只关注一件事；**绝不直接推送到 master**，先开功能分支，确认后再合并。
- **绝不提交 .env、凭据或密钥**，也绝不读取、输出或记录 API key、私钥、token、助记词。
- 提交前必须编译通过；硬件在环测试（pytest-embedded）非必跑项。
