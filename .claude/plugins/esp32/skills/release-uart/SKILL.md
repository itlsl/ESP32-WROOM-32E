---
name: release-uart
description: 释放 ESP32 的 USB 串口通道：关闭持有串口的 monitor 会话，并通过 usbipd detach 把 COM 口归还 Windows，供开发者用自己的串口工具（SSCOM、MobaXterm、串口助手）连接 ESP32。也可用于烧录前腾出串口。Use when the developer wants to use the ESP32 serial port themselves, or when a flash fails because the port is busy — 触发词：释放串口、归还串口、我要用串口、我要用sscom、断开串口、释放uart、串口被占了、flash 报端口忙。
---

# 释放 ESP32 串口通道

## 适用场景

- 开发者想亲自用串口工具（MobaXterm、SSCOM、串口助手等）连 ESP32 调试口
- `idf.py flash` 报串口被占，需要腾出串口
- 需要把 COM 口还给 Windows 侧的烧录工具

**串口是独占资源**：WSL 挂载期间（usbipd `Attached`），Windows 侧程序打不开 COM 口，必须先归还。

## 释放流程

### 1. 关闭持有串口的会话（会话不存在则跳过，不报错）

```bash
tmux kill-session -t esp32-monitor 2>/dev/null
```

### 2. 确认没有别的进程还占着串口

```bash
fuser -v /dev/ttyUSB* 2>&1
```

有输出说明还有进程持有串口，**必须先让那些进程退出再继续**（常见残留：另一个终端里的 `idf.py monitor`、Windows 侧串口工具），否则 detach 会失败。

### 3. 动态查 ESP32 USB 串口的当前 BUSID（不写死）

```bash
ESP32_USB_IDS="1a86:7523|1a86:55d4|10c4:ea60|0403:6001|303a:1001"
BUSID=$(usbipd list | awk '/^Connected:/{f=1;next} /^Persisted:/{f=0} f && NF>=3' \
        | awk -v ids="^($ESP32_USB_IDS)$" '$2 ~ ids {print $1}' | head -1)
```

### 4. detach 归还 COM 口

**需管理员权限，执行前告知开发者：Windows 会弹 UAC 窗口，点"是"。**

```bash
PS="/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe"
"$PS" -Command "Start-Process 'C:\Program Files\usbipd-win\usbipd.exe' -ArgumentList 'detach','--busid','$BUSID' -Verb RunAs -Wait"
```

### 5. 验证归还成功

```bash
usbipd list | awk '/^Connected:/{f=1;next} /^Persisted:/{f=0} f && NF>=3' | grep "$BUSID"
ls /dev/ttyUSB* 2>&1        # 应已消失
```

状态应从 `Attached` 变回 `Shared`，`/dev/ttyUSB*` 应已消失。

## 汇报（必须执行）

| 项 | 结果 |
|---|---|
| monitor 会话 | 已关闭 / 本就不存在 |
| 残留占用进程 | 无 / 列出 PID 并说明 |
| COM 口 | 已归还 Windows（BUSID 状态 Shared）/ detach 失败原因 |
| 串口节点 | `/dev/ttyUSB*` 已消失 / 仍存在（异常） |

成功后提醒开发者：现在可以用串口工具连接 ESP32 对应的 COM 口（115200 8N1）。

## 注意事项

- 只释放 UART，不动其他 tmux 会话
- 释放后开发者要再用 Claude Code 操作板子，直接调 `/esp32:uart`，技能会自动重新 attach + 校验
- bind 状态保留（`Shared`），下次只需 attach，UAC 只弹一次
- 若 detach 报 `Device busy`，先按第 2 步杀掉残留占用进程再重试
- **不要**用 `bind --force` 抢占，那会影响 Windows 侧的设备绑定
