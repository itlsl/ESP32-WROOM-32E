# esp32 — ESP32 开发技能集

ESP32 开发闭环：`build` 编译 → `flash` 烧录 → `monitor` 看日志，
外加 WSL 环境下的串口接入与释放。

## 技能

| 技能 | 用途 | 对应命令 |
|---|---|---|
| `/esp32:build` | 编译固件，解读编译错误与分区表剩余空间 | `idf.py build` |
| `/esp32:flash` | 烧录到板子，含前置检查与失败诊断 | `idf.py flash` |
| `/esp32:monitor` | 看运行日志并与之交互（tmux 持久会话） | `idf.py monitor` |
| `/esp32:uart` | 把 ESP32 的 USB 串口挂载进 WSL（usbipd 透传） | `usbipd bind/attach` |
| `/esp32:release-uart` | 释放串口，把 COM 口归还 Windows | `usbipd detach` |

## 环境约定

- **ESP-IDF**：v6.1，`IDF_PATH=/home/USER/esp/esp-idf`，Python 环境 `idf6.1_py3.10_env`
- **板子**：ESP32-WROOM-32E，目标芯片 `esp32`
- **串口**：ESP32 插在 Windows 上，靠 `usbipd-win` 透传进 WSL，产出 `/dev/ttyUSB0`
- **项目根 / 端口 / 芯片型号**：记录在项目根的 `CLAUDE.local.md`，技能一律从那里读

## 串口独占（最容易踩的坑）

ESP32 的串口同一时刻只能被一个进程持有：

```
Windows 串口工具 ←── COM 口 ──→ WSL /dev/ttyUSB0 ←── idf.py monitor / idf.py flash
```

- `monitor` 开着 → `flash` 必失败
- WSL 挂着 → Windows 侧打不开 COM 口（正常现象，不是故障）

所以流程是：`/esp32:uart` 挂载 → `/esp32:flash` 烧录 → `/esp32:monitor` 看日志 →
要再烧就 `/esp32:release-uart` 或先关 monitor 会话。

## 与 board-verify（RK3562）的差异

| | board-verify | esp32 |
|---|---|---|
| 串口上跑的是 | Linux shell | 裸机应用，无 shell |
| 会话工具 | picocom | `idf.py monitor` |
| 就绪判据 | shell 提示符 | 复位后出现启动 banner |
| 交互 | 发命令 + 哨兵等回显 | 只有日志流 |

**ESP32 没有 shell**，因此 RK3562 那套「哨兵模式发命令等回显」不适用，
对应的机制是「复位 → 等 `ESP-ROM:` / `boot: ESP32` banner」。
