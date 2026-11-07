---
name: uart
description: 把 ESP32 的 USB 串口接入 WSL（usbipd-win 透传），让 idf.py flash / idf.py monitor 能访问串口。**任何时候开发者提到 ESP32 的串口（连接串口、连串口、连一下串口、串口连上了吗、打开串口、看串口日志、烧录、monitor）都必须先走本技能，不要自己手敲 usbipd / lsusb / dmesg 命令。** ESP32 板子插在 Windows 上，WSL 侧默认看不到设备，必须用 usbipd 按 USB 芯片的 VID:PID 动态查找 BUSID 后 bind + attach，产出 /dev/ttyUSB*，再接 /esp32:monitor。Use when the ESP32 serial port is not visible in WSL — 触发词：连接串口、连串口、连一下串口、串口、串口连上了没、打开串口、接入串口、挂载串口、插板子了、串口不可见、找不到串口、No serial ports found、flash 报找不到端口、monitor 连不上、要烧录了、看串口日志。
---

# ESP32 串口接入（WSL）

## ⛔ 强制入口：碰到串口先走本技能

**只要开发者的话里出现「串口」二字（或要做 flash / monitor / 看日志 / 烧录 / 确认板子在线），第一步就调用本技能。**

**禁止**自己手敲 `usbipd list` / `usbipd bind` / `usbipd attach` / `lsusb` / `dmesg | grep ttyUSB`
去「试探」串口状态。原因：

- `usbipd list` 里 `Persisted:` 段是**历史记录**，设备当前并不在 Windows 上，
  照着它找 BUSID 会挑中一个根本没插的设备。
- `bind` 状态判断错了会漏掉必要步骤（`Not shared` → `Shared` → `Attached` 是三态，
  不是两态）。
- `attach` 不提权会静默失败或只做一半，错误信息还被吞掉。
- BUSID 每次插拔/换口都会变，手搓一次漏一次，下次排查又得重来。

本技能把这些判断固化成了步骤，照着走就行。

### 「连接 ESP32 的串口」标准动作

开发者说「连接串口 / 连一下串口 / 打开串口」时，完整动作是**两步**：

| 步骤 | 动作 |
|------|------|
| 1 | 跑本技能下面的「串口接入流程」，把 `/dev/ttyUSB*` 挂出来 |
| 2 | 接着调用 **`/esp32:monitor`** 起 tmux 会话，抓启动 banner，确认板子活着 |

只做第 1 步就汇报「已连接」是不完整的 —— **没有 monitor 会话就没有串口在跑**，
开发者想看的日志拿不到。

> 若 `/dev/ttyUSB*` 已存在且 monitor 会话已存在，说明之前接过了，
> 直接 `/esp32:monitor` 抓日志即可。

## 适用场景

ESP32 板子的 USB 线插在 **Windows** 上，而 ESP-IDF 跑在 **WSL** 里，WSL 默认看不到任何 USB 设备。
本技能负责把 USB 串口适配器透传进 WSL，产出 `/dev/ttyUSB*`，使 `idf.py flash` / `idf.py monitor` 可用。

**如果 `/dev/ttyUSB*` 已存在，说明已挂载，可直接进入 `/esp32:flash` 或 `/esp32:monitor`。**

## 连接参数

| 参数 | 值 |
|---|---|
| 挂载方式 | `usbipd-win`（Windows 侧）+ `usbipd` CLI（WSL 侧） |
| WSL 侧 usbipd | `~/.local/bin/usbipd`（符号链接到 Windows 的 `usbipd.exe`），已在 PATH |
| 串口设备 | `/dev/ttyUSB0`（CH34x/CP210x/FTDI 驱动名统一为 `ttyUSB`） |
| 波特率 | 115200（ESP32 默认；`idf.py monitor` 会自动从 `build/project_description.json` 读取，一般不用手动指定） |

**WSL 注意**：CH340 / CP2102 接在 Windows 侧，WSL 里看不到，需用 `usbipd-win` 挂载。
**BUSID 会随插拔/换口变化，绝不写死**——每次按 VID:PID 动态查找。

### 候选 VID:PID（ESP32 常用 USB 转串口芯片）

| VID:PID | 芯片 | 备注 |
|---|---|---|
| `1a86:7523` | CH340 | 最常见 |
| `1a86:55d4` | CH343 / CH9102 | WCH 新款 |
| `10c4:ea60` | CP2102 / CP2104 | Silicon Labs |
| `0403:6001` | FTDI FT232 | |
| `303a:1001` | ESP32-S3 / C3 原生 USB | USB-Serial-JTAG，**不经过 USB 转串口芯片** |

> ⚠️ `1a86:e396` 是 WCH 的 USB2.0 Ethernet 芯片，**不是**串口，不要误选。

## 串口接入流程（每次使用前检查，全自动）

### 1. 已挂载则直接返回

```bash
ls /dev/ttyUSB* 2>/dev/null
```

有输出 → 跳到步骤 5（权限检查）。

### 2. 动态查找 ESP32 的 USB 串口

```bash
ESP32_USB_IDS="1a86:7523|1a86:55d4|10c4:ea60|0403:6001|303a:1001"

usbipd list | awk '/^Connected:/{f=1;next} /^Persisted:/{f=0} f && NF>=3' \
  | awk -v ids="^($ESP32_USB_IDS)$" '$2 ~ ids'
```

> 只解析 `Connected:` 段——`Persisted:` 段是历史记录，设备当前并不在 Windows 上。

**按命中数量处理：**

| 命中 | 处理 |
|---|---|
| 0 行 | 提醒开发者：**ESP32 的 USB 线没插，或板子没上电，或用的是不常见的 USB 芯片**。请插好后重试；若是特殊芯片，把它的 VID:PID 加进 `ESP32_USB_IDS` 后重试 |
| 1 行 | 自动使用该 BUSID，继续步骤 3 |
| >1 行 | 列出全部候选（BUSID / VID:PID / 设备名 / 状态）让开发者指定，**不要擅自选** |

### 3. bind（仅当状态为 Not shared）

同一个口插拔时 bind 会保持；换口或换设备才需要重新 bind。

```bash
BUSID=<步骤2选出的 BUSID>
STATE=$(usbipd list | awk -v b="$BUSID" '$1==b {print $NF}')
```

`STATE` 为 `Not shared` 时执行 bind：

```bash
PS="/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe"
"$PS" -Command "Start-Process 'C:\Program Files\usbipd-win\usbipd.exe' -ArgumentList 'bind','--busid','$BUSID' -Verb RunAs -Wait"
```

### 4. attach 进 WSL（每次重新插拔 / Windows 重启后都要）

**首选：不提权的直调命令**（实测 usbipd-win 5.x + mirrored 网络模式下可用，
不需要 UAC 弹窗，也最不容易失败）：

```bash
PS="/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe"
"$PS" -Command "usbipd attach --busid $BUSID --wsl" 2>&1
```

- 返回 `Device with busid '5-2' is already attached to a client.` → **已经挂上了，是成功**，
  往下走第 5 步。
- 返回 `Option '--wsl' is required.` → 版本较老，命令写成 `usbipd attach --busid $BUSID` 即可。
- 报 `administrator` 权限错误 → 才需要提权版本：

```bash
"$PS" -Command "Start-Process 'C:\Program Files\usbipd-win\usbipd.exe' -ArgumentList 'attach','--wsl','--busid','$BUSID' -Verb RunAs -Wait"
```

**执行提权版本前必须告知开发者：Windows 会弹 UAC 窗口，请点"是"。**

挂载后回 WSL 再次 `ls /dev/ttyUSB*`，并用 `dmesg | tail` 确认驱动注册成功
（应能看到 `ch341` / `cp210x` / `ftdi_sio` 字样）。

**若 `usbipd list` 里状态仍是 `Shared`、且 ttyUSB 未出现，立即诊断**——跑一次 attach 看完整错误信息：

```bash
"$PS" -Command "usbipd attach --busid $BUSID --wsl" 2>&1
```

| 错误关键字 | 原因 | 处理 |
|---|---|---|
| `Device busy (exported)` + `appears to be used by Windows` | **Windows 串口工具占着 COM 口**（实测：MobaXterm，SSCOM / 串口助手 / RKDevTool 同理） | 提醒开发者关闭占用 COM 口的 Windows 程序后重试；不要擅自 `bind --force` 抢占 |
| `administrator` 权限错误 | UAC 提权没成功 | 改用上面的提权命令，提醒开发者点 UAC 弹窗 |
| `already attached to a client` | 已挂载 | 视为成功，继续第 5 步 |
| 其他 | 未知 | 停下告知开发者，不要自行处理 |

若设备挂上了但没有 ttyUSB 节点，说明 WSL 内核缺对应驱动
（CH34x 需要 `CONFIG_USB_SERIAL_CH341`，CP210x 需要 `CONFIG_USB_SERIAL_CP210X`），需编译自定义 WSL 内核——遇到时停下告知开发者，不要自行处理。

### 5. 串口权限检查（实测踩过的坑）

`/dev/ttyUSB*` 属 `root:dialout`（660），用户不在 `dialout` 组时 `idf.py flash` / `idf.py monitor` 会报权限错误。

```bash
ls -l /dev/ttyUSB*          # 应为 root:dialout
id -nG | tr ' ' '\n' | grep -qx dialout && echo "在 dialout 组" || echo "不在 dialout 组"
```

不在组时（修复是**一次性**的）：

```bash
sudo usermod -aG dialout <用户>   # 永久生效（重新登录后），usbipd 重新挂载也有效
sudo chmod 666 /dev/ttyUSB0       # 临时放开，本次会话立即可用
```

### 6. 回填串口端口

把实际端口（如 `/dev/ttyUSB0`）写回 `CLAUDE.local.md` 的"ESP32 项目信息"表格，
后续 `/esp32:flash` 和 `/esp32:monitor` 会统一使用该端口。

## 汇报格式（必须执行）

| 项 | 结果 |
|---|---|
| ESP32 USB 设备 | BUSID + VID:PID + 芯片型号 |
| 串口节点 | `/dev/ttyUSB*` 路径，或"未挂载" |
| 权限 | 在/不在 dialout 组 |
| ESPPORT | 已写入 `CLAUDE.local.md` 的值 |
| **monitor 会话** | tmux 会话名 + 是否已抓到启动 banner |

挂载成功后接着调用 `/esp32:monitor` 起会话，**汇报里必须写清 monitor 会话在不在、日志里看到了什么**。
只有「串口挂上了」而没有会话和日志，不能算「连接完成」。

## 注意事项

- 多个 ttyUSB 设备时（如同时接了 4G 模块），先用 `dmesg | grep ttyUSB` 区分哪个是 ESP32 的
- `usbipd list` 里找不到匹配行，多半是 USB 线没插 / 板子没上电 / 芯片型号不在候选表里，**先让开发者确认硬件状态，不要盲目重试**
- 挂载后**不要**顺手把 COM 口 detach 掉，需要归还给 Windows 时用 `/esp32:release-uart`
- 本技能只管接入，**不做任何编译或烧录**
