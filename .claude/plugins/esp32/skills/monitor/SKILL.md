---
name: monitor
description: 通过 idf.py monitor 看 ESP32 的运行日志并与之交互（tmux 持久会话），含就绪探测（复位后等启动 banner）、日志抓取、崩溃 backtrace 分析、内置快捷键说明。**开发者说「连接串口 / 连一下串口 / 打开串口」时，串口挂载完成后紧接着就要调用本技能**（挂载 ≠ 连上，没有 monitor 会话就拿不到任何日志）。Use when ESP32 program output or logs need to be inspected — 触发词：连接串口、连串口、连一下串口、串口连上了没、看日志、看串口输出、看串口日志、监控、monitor、程序跑起来了吗、打印了什么、崩溃了、panic、backtrace、看输出、跑一下看看。
---

# ESP32 日志监控与交互

## ⛔ 强制入口：看日志必须走本技能

**开发者说「看日志 / 看串口输出 / 看串口日志 / 程序跑起来了吗 / 打印了什么」时，第一步就调用本技能。**

**禁止**自己手敲 `cat /dev/ttyUSB0` / 前台跑 `idf.py monitor` / `tmux new-session` 去「看一眼日志」。原因：

- **`cat /dev/ttyUSB0` 会抢走串口**，把正在跑的 monitor 会话打断，之后谁都读不到日志。
- **前台跑 `idf.py monitor` 会永远挂住**，会话就此卡死。
- 本技能的 tmux 会话是**持久**的，可以反复 `capture-pane` 抓日志；
  临时起一个会话抓一次就杀，等于每次都要重新复位板子。

## 适用场景

程序烧录后看它在板子上干了什么、打印了什么、是否崩溃。

## 铁律

1. **必须走 tmux 持久会话，禁止前台阻塞式跑 `idf.py monitor`**——前台跑会永远挂住，Claude 无法继续
2. **ESP32 没有 shell**——不要用 RK3562 那套「哨兵模式发命令等回显」的思路；ESP32 串口上是**单向日志流**
3. **不假设 IDF 环境已激活**，也不假设 tmux 会话已存在——每次先自检
4. 抓日志用 `tmux capture-pane`，**不要**用 `cat /dev/ttyUSB0`（会抢走串口）

## ESP32 与 Linux 板的根本差异

| | RK3562（board-verify） | ESP32（本技能） |
|---|---|---|
| 串口上跑的是 | Linux shell | 裸机应用（无 shell） |
| 「就绪」判据 | 看到 shell 提示符 | **复位后看到启动 banner** |
| 交互方式 | 发命令 + 哨兵等回显 | 只有日志流；应用若注册了 stdin handler 才能收字符 |
| 交互式终端 | picocom | `idf.py monitor` |

**ESP32 的「就绪探测」= 复位芯片 → 等启动 banner 出现。**
banner 标志（命中任一即可）：

```
ESP-ROM:esp32-...        ← ROM bootloader，最可靠
rst:0x1 (POWERON_RESET)  ← 复位原因
boot: ESP32              ← ESP-IDF 启动横幅
```

## 工作流程

### 1. 环境自检

```bash
[ -n "$IDF_PATH" ] || . ~/esp/esp-idf/export.sh >/dev/null 2>&1
```

### 2. 读取项目配置

```bash
LOCAL_MD=$(for d in "$PWD" "$(dirname "$PWD")" "$(dirname "$(dirname "$PWD")")" \
                     "$(dirname "$(dirname "$(dirname "$PWD")")")"; do
    [ -f "$d/CLAUDE.local.md" ] && { echo "$d/CLAUDE.local.md"; break; }
done)
[ -z "$LOCAL_MD" ] && LOCAL_MD="/home/USER/ESP32-WROOM-32E/CLAUDE.local.md"

ROOT=$(awk -F'`' '/^\| 项目根 \|/ {print $2; exit}' "$LOCAL_MD")
ESPPORT=$(awk -F'`' '/^\| 串口设备 \|/ {print $2; exit}' "$LOCAL_MD")
export ESPPORT
```

`idf.py monitor` 需要项目的 `build/project_description.json` 来取波特率和 ELF 符号，
**必须在项目根下运行**。`ROOT` 为空 → 问开发者要项目路径并写回 `CLAUDE.local.md`，再重跑。

### 3. 串口挂载检查

```bash
ls /dev/ttyUSB* 2>/dev/null
```

**没有输出 → 停下，引导开发者执行 `/esp32:uart`**，不要自己挂。

### 4. 建立 / 复用 tmux 会话

```bash
SESSION=esp32-monitor
tmux has-session -t $SESSION 2>/dev/null \
  || tmux new-session -d -s $SESSION \
       "cd '$ROOT' && . '$IDF_PATH/export.sh' >/dev/null 2>&1 && idf.py monitor"
```

会话名固定为 `esp32-monitor`（与 `CLAUDE.local.md` 一致）。
命令里显式 source `export.sh`，因为 tmux 会话的环境取决于创建时的 shell，**不能假设已激活**。

### 5. 就绪探测（复位 → 等 banner）

`idf.py monitor` 启动时会自动复位芯片一次，通常几秒内就能看到 banner。
如果会话已存在但日志是旧的，发一次复位让它重新出 banner：

```bash
tmux send-keys -t esp32-monitor C-t C-r
```

然后轮询等待 banner（**禁止用固定 sleep 猜**，见下方轮询模式）：

```bash
for i in $(seq 1 40); do                              # 0.5s 轮询，总超时 20 秒
    tmux capture-pane -t esp32-monitor -p -S -200 | grep -qE "ESP-ROM:|rst:0x|boot: ESP32" && break
    sleep 0.5
done
tmux capture-pane -t esp32-monitor -p -S -200
```

- 20 秒内没出现 banner → 明确报告"未在 20 秒内检测到启动 banner"，**不许瞎猜程序跑起来了**
- 没看到 banner 的常见原因：板子没上电、复位电路有问题、程序没烧进去（用 `/esp32:flash` 重烧）

### 6. 抓取日志

```bash
tmux capture-pane -t esp32-monitor -p -S -200     # 最近 200 行
tmux capture-pane -t esp32-monitor -p -S -200 | grep -iE "error|panic|abort|assert"
```

只把**关键行**汇报给开发者，不要倾倒整屏。

### 7. 与应用交互（可选）

如果应用注册了 stdin handler（`esp_vfs_dev_uart_use_driver` + `esp_vfs_dev_uart_set_rx_line_endings` 等），
可以往会话里发字符：

```bash
tmux send-keys -t esp32-monitor "hello" Enter
```

**不确定应用是否收 stdin 时不要乱发**——多数 ESP32 示例程序不读 stdin，发了也没反应，
但会让开发者误以为程序卡死。先在汇报里说明这一点。

## 轮询模式（禁止用 sleep 猜）

所有"等待某段输出出现"的场景统一用轮询：

```bash
for i in $(seq 1 40); do
    tmux capture-pane -t esp32-monitor -p -S -200 | grep -qE "$PATTERN" && break
    sleep 0.5
done
```

- 轮询间隔 0.5 秒，串口输出慢，超时给足 20~30 秒
- 超时**必须如实报告**"未在 N 秒内出现 X"，不要编造结果

## monitor 内置快捷键（必须告知开发者）

| 快捷键 | 动作 |
|---|---|
| `Ctrl+T Ctrl+R` | 通过 RTS 复位 ESP32 |
| `Ctrl+T Ctrl+F` | **重新编译并烧录整个项目**（fast reflash） |
| `Ctrl+T Ctrl+A` | 只重编译烧录 app |
| `Ctrl+T Ctrl+E` | 完整烧录（关闭 fast reflash） |
| `Ctrl+]` | 退出 monitor |

`Ctrl+T Ctrl+F` 会在 monitor 内部释放串口 → 烧录 → 重新打开串口，
这是**最省事的迭代闭环**：一个会话里就能改代码→烧录→看结果。

> 注意 `Ctrl+T Ctrl+*` 组合在 `tmux send-keys` 里要分两次发：`C-t C-r`。

## 人机共享

开发者随时可在另一个终端接管：

```bash
tmux attach -t esp32-monitor      # 接管/观看
# 退出 attach：Ctrl-B 然后按 D
```

汇报里**必须告知开发者这个入口**。

## 日志过滤（可选）

日志太吵时，用 `--print-filter` 限制输出：

```bash
idf.py monitor --print-filter "wifi:DEBUG,*:INFO"
```

建会话时带上即可。要改过滤级别就得重建会话（先 `tmux kill-session`）。

## 汇报格式（必须执行）

| 项 | 结果 |
|---|---|
| 项目根 | 路径 |
| 串口 | `/dev/ttyUSB*` |
| tmux 会话 | `esp32-monitor` 已建立 / 已复用 |
| 就绪探测 | ✅检测到启动 banner（附 banner 行）/ ❌20 秒未检测到 |
| 程序输出 | 关键日志行（精选，不要倾倒全屏） |
| 异常 | 有 panic / backtrace 时贴出栈和出错行 |
| 接管入口 | `tmux attach -t esp32-monitor` |

### 崩溃分析

ESP-IDF v5+ 默认开启 backtrace，panic 时自动打印调用栈。汇报时必须给出：

1. panic 的类型和原因行（如 `Guru Meditation Error: Core 0 panic'ed (LoadProhibited) ...`）
2. **回溯栈**（`Backtrace: 0x400d...: ...` 列表）
3. 若栈顶符号能解析到本项目源码，指出是哪个函数哪一行

栈顶是 `0x4...` 之类无符号地址时，说明该地址不在 ELF 符号表里——如实说明，不要臆测函数名。

## 注意事项

- monitor 会话**持有串口**，期间 `/esp32:flash` 会失败——要烧录先关会话
- 板子程序若进入无限循环打印，会把 tmux 滚屏刷满；用 `capture-pane -S -200` 限制读取量
- 应用崩溃后 chip 会自动重启，banner 会重复出现——这是正常的，看第二次启动是否正常
- 不要用 `timeout 60 cat /dev/ttyUSB0` 裸读串口，那会把串口抢走并打断 monitor 会话
