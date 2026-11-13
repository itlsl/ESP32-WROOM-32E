# ESP32-WROOM-32E

ESP32 嵌入式固件开发仓库。仓库内可并存多个相互独立的 ESP-IDF 项目，每个项目自带 CMake 工程结构。

- **技术栈**：ESP-IDF v6.1、C / FreeRTOS / CMake
- **类型**：嵌入式固件开发（ESP32 裸机应用）
- **源码**：各子项目独立目录（见下方项目清单）
- **Claude Code**：v2.1.293.586
- **ESP-IDF 安装位置**：`~/esp/esp-idf`（不入 git）

## 项目清单

仓库内每个子目录是一个独立的 ESP-IDF 项目，互不共享构建产物，各自持有自己的 `sdkconfig`、分区表和 `build/`。

| 项目 | 路径 | 芯片 | 说明 |
|------|------|------|------|
| multi_zone_thermo | `multi_zone_thermo/` | esp32 | 多路多温区温控，WiFi 远程控温。入口 `main/multi_zone_thermo.c` |
| green_pod | `green_pod/` | esp32 | 多路多温区温控，**不上云**，改用 TCP 连本地终端（RK3562）。入口 `main/green_pod.c` |

本文档描述的约定对**所有**子项目通用。下面的命令里 `<项目>` 一律指代本表中的路径。

新增项目时：新建独立目录，在交互终端里执行 `idf idf.py create <name>` 初始化，在本表登记一行。

## 命令

**ESP-IDF 环境已挂在 `~/.bashrc` 里，`idf` 是一个 shell 函数。**

### 交互终端（开发者在终端里）

```bash
idf                                  # 只激活环境，之后本终端可直接用 idf.py
idf idf.py <命令>                    # 激活并执行单条命令（一步到位，推荐）
```

所有 `idf.py` 命令用 `-C <项目路径>` 指定项目根，不依赖当前工作目录：

```bash
idf idf.py -C <项目> build          # 编译
idf idf.py -C <项目> flash          # 编译并烧录
idf idf.py -C <项目> monitor        # 看日志（会独占串口，前台阻塞）
idf idf.py -C <项目> fullclean      # 清干净重编（改了 sdkconfig 后建议执行）
```

例：`idf idf.py -C multi_zone_thermo build`。

### 非交互 shell（Claude 的 Bash 工具、tmux）

非交互 shell 不读 `~/.bashrc`，**`idf` 函数不存在**。先激活环境再执行：

```bash
. ~/esp/esp-idf/export.sh >/dev/null 2>&1     # Claude 的 Bash 工具里用这个
idf.py -C <项目> build
```

tmux 会话里用 `bash -i` 强制交互式，让 `.bashrc` 被加载：

```bash
tmux new-session -d -s esp32-monitor "cd <项目> && bash -i -c 'idf idf.py monitor'"
```

串口挂载（板子插在 Windows 上，WSL 默认看不到 USB）：

```bash
usbipd list                          # 动态查 BUSID + VID:PID，绝不写死
```

**烧录参数**：串口端口从 `CLAUDE.local.md` 读取，通过 `ESPPORT` 环境变量传入；不传则由 idf.py 自动探测。

硬件在环测试（`idf idf.py create` 生成的模板自带 `pytest_hello_world.py`，需板子在线；
已删除的 hello_world 里那份随项目一起没了，新建的子项目会重新带一个）：

```bash
idf idf.py -C <项目> pytest           # 需已安装 pytest-embedded 系列包
```

pytest-embedded 当前**未安装**，需要时再装；它不是提交前的必跑项。

## 护栏

- 提交前必须编译通过。本项目无独立 lint 工具链。硬件在环测试非必跑项。
- 绝不提交 .env、凭据或密钥。
- 绝不读取、输出或记录 API key、私钥、token 或助记词。
- 绝不直接推送到 master。先开功能分支，确认后再合并。
- 绝不运行破坏性命令（rm -rf /、DROP TABLE）。
- 优先编辑现有文件，而不是新建文件。
- 提交保持小而聚焦。一个提交只关注一件事。
- 会话中绝不编辑 CLAUDE.md。笔记写进 CLAUDE.local.md。
- 会话中绝不开关 hooks、MCP 服务器或插件。
- 对话中绝不切换模型。需要更强模型时使用子代理。
- 运行时通过 Read 工具加载 memory。绝不把 memory 内容粘贴进 CLAUDE.md。
- 探索时优先使用 `--quiet` 或 `--short` 标志。完整输出仅用于调试。
- 大改动先用 `git diff --stat`，再看完整 diff。
- 解释控制在 1-2 句话。先给结论，再说推理。

## ESP32 操作铁律

串口和开发板是独占资源，违反这几条会导致烧录失败或误判程序状态。

- **串口独占**。烧录前用 `fuser -v /dev/ttyUSB*` 确认无进程占用。monitor 会话持有串口，必须先 `tmux kill-session -t esp32-monitor` 再烧录。
- **BUSID 绝不写死**。每次用 `usbipd list` 按 VID:PID 动态查找（CH340 `1a86:7523`、CH343 `1a86:55d4`、CP210x `10c4:ea60`、FTDI `0403:6001`、原生 USB `303a:1001`）。
- **不要擅自 `--force` 抢占端口**。Windows 侧串口工具（MobaXterm / SSCOM / 串口助手）占用 COM 口时，让开发者自行关闭，不抢占。
- **挂载后 Windows 侧打不开 COM 口是正常现象**，不是故障 —— 设备已被 attach 进 WSL。
- **ESP32 没有 shell**。串口上是单向日志流，不要用「发命令等回显」的思路判断程序状态。程序是否跑起来，看复位后有没有启动 banner。
- **不要用 `cat /dev/ttyUSB0` 裸读串口**，那会抢走端口并打断 monitor 会话。用 `tmux capture-pane` 读日志。
- **烧录成功判据是 `Hash of data verified.`**，缺这句不算成功。
- **连不上时手动进下载模式**：按住 BOOT → 短按 EN → 松开 BOOT，然后立刻重新烧录。
- **检查 flash size 配置**。`CONFIG_ESPTOOLPY_FLASHSIZE` 必须与板子实际容量一致，否则启动时会告警 `Detected size(...) larger than the size in the binary image header`。
- **烧录失败不要连续重试超过一次**，先按技能里的诊断表定位原因。

## 压缩生存指南

上下文被压缩时，保留以下项目要点：

### 必须保留
- 项目：（ESP32 嵌入式固件开发，仓库内多个独立 ESP-IDF 项目并存）
- 项目清单：各子项目路径与芯片型号
- ESP-IDF 路径 `~/esp/esp-idf`，串口挂载方式（Windows + usbipd + WSL）
- 当前任务、分支名和本次会话已做出的决策
- 团队记忆位置：`memory/`（压缩后重新加载 `decisions.md`）

### 可以丢弃
- 冗长的工具输出、文件列表和探索结果
- 已解决的讨论和已完成的子任务
- 完整文件内容（需要时压缩后重读）

### 自定义 /compact
使用 `/compact` 时附带："Preserve project context: ESP-IDF project layout, build/flash/monitor commands, serial port, current task, and key decisions."

## 工作流原则

- **先规划。** 写任何代码之前，先描述方案并等待批准。非平凡的改动先用 `/plan` 或 `/assumptions`。
- **编码前先澄清。** 需求有歧义时，先提问澄清再写代码。
- **编码前先调研。** 修改陌生代码前，启动 explorer 子代理（Task 工具的 Explore 类型）梳理代码。保持主上下文干净。
- **建议测试。** 写完代码后，列出边界情况并建议应覆盖的测试用例。
- **拆分大改动。** 如果一个任务需要改动超过 3 个文件，先停下来拆成更小的任务。
- **测试优先调试。** 遇到 bug，先写一个复现它的测试，然后修复直到测试通过。
- **完成前先验证。** 提交前运行测试、lint 和类型检查。绝不假设代码能跑而不实际运行。
- **文档同步。** 修改源码时必须同步修改对应的 README.md：功能行为、配置项、接口、硬件接线、目录结构变了，文档就要跟着改，不允许文档落后于代码。
- **立即修复失败。** 测试或 lint 失败时，当场诊断并修复根因。不要留到以后。
- **从纠正中学习。** 每次被纠正，反思哪里出了问题并计划避免再犯。
- **追求优雅。** 代码跑通后，考虑一轮重构。让代码比你接手时更好。
- **保存经验。** 自动记忆负责个人连续性。团队知识（决策、模式、踩坑）用 `/remember`。
- **编辑而非重启。** 改进提示词或方案时，编辑上一条消息而不是开新会话。相关问题合并到一条消息里问。

## 文档约定

每个子项目、每个组件都要有自己的 README.md，布局与 `multi_zone_thermo` 一致：

```
<项目>/
├── README.md              项目总览：能干什么、硬件接线、目录结构、编译烧录、配置项、已知限制
├── main/
│   └── README.md          入口层：初始化顺序、周期任务、版面、依赖
└── components/
    ├── README.md          组件索引与依赖关系图
    └── <组件名>/
        ├── README.md      该组件的职责、对外接口、依赖、踩过的坑
        └── CMakeLists.txt
```

- **组件的职责、对外接口、依赖、踩过的坑** 这四项是每个组件 README 的必填内容。
- **新建组件必须同时建 README.md**，不许留空。删组件要把它的 README 一起删。
- **改代码就改 README**：功能行为、配置项、接口、硬件接线、目录结构任一变化，
  对应的 README 必须同一轮改掉，不允许文档落后于代码。
- **组件改名 / 删除 / 拆分** 时，`components/README.md` 的索引与依赖关系图要同步改。

## 项目规则

- 函数保持小而聚焦。每个函数只做一件事并把它做好。
- 快速失败：在系统边界校验输入。尽早返回错误，避免深层嵌套。
- 不用魔法数字或字符串。有语义的值用命名常量。
- 依赖向内流动：外层依赖内层，绝不反向。核心逻辑零框架导入。
- 每个公共函数和模块都有 doc 注释，解释其目的而非复述实现。
- 副作用（I/O、网络、数据库）隔离在边缘。核心逻辑纯粹，无需 mock 即可测试。

## ESP-IDF 工程约定

以下约定对每个子项目分别适用，约定写在子项目自己的目录里。

- **组件注册**：源文件用 `idf_component_register(SRCS ...)` 注册，不要手动改链接脚本或顶层 CMakeLists。
- **日志**：用 `ESP_LOGI` / `ESP_LOGW` / `ESP_LOGE`。裸 `printf` 只在演示模板里用。
- **app_main 不阻塞**：`app_main` 里做耗时操作会拖住启动。长任务用 `xTaskCreate` 建 FreeRTOS 任务，延时用 `vTaskDelay`。
- **错误处理**：检查 `esp_err_t` 返回值，用 `ESP_ERROR_CHECK` 或显式分支处理，不忽略。
- **组件目录**：自建组件放子项目的 `components/<name>/`，各自带 `CMakeLists.txt`，不要把多个组件塞进 `main/`。
- **sdkconfig 与分区表提交进 git**：每个子项目各有一份，是团队共享的项目配置，不要跨项目混用。改 sdkconfig 用 `idf idf.py -C <项目> menuconfig`，改完 `fullclean` 重编。改分区表记得同步 `partitions.csv`。
- **每次编译后核对分区余量**：日志里 `Smallest app partition is ... free` 的百分比低于 10% 必须告知开发者。

## 技能

`.claude/plugins/esp32/` 提供 5 个项目级技能：

| 技能 | 用途 |
|------|------|
| `esp32:uart` | 把 ESP32 的 USB 串口挂载进 WSL（usbipd bind + attach） |
| `esp32:build` | 编译 ESP32 程序，产出 bootloader / 分区表 / app 三件套 |
| `esp32:flash` | 烧录固件到板子，含前置检查与失败诊断 |
| `esp32:monitor` | 通过 tmux 持久会话看串口日志、分析 panic backtrace |
| `esp32:release-uart` | 把 COM 口从 WSL 归还给 Windows，供开发者用自己的串口工具 |

技能里的串口路径与参数以 `CLAUDE.local.md` 为准；各子项目的位置见上方项目清单。

## 记忆

两套记忆系统协同工作：

- **自动记忆**（`~/.claude/projects/`）：个人笔记，每次会话自动加载。
- **团队记忆**（`memory/`）：git 跟踪的团队共享知识。

团队记忆文件——需要上下文时通过 Read 工具加载：

- `memory/decisions.md` — 架构决策及理由
- `memory/gotchas.md` — 踩坑记录、已知问题、行不通的做法

用法说明见 `memory/MEMORY-README.md`。

本机相关的信息（当前活动项目、串口设备、波特率、tmux 会话名）放在 `CLAUDE.local.md`，该文件不入 git。

## 当前上下文

_本章节每次会话更新。以上内容均为静态。_

- **当前任务**：（无）
- **分支**：master
