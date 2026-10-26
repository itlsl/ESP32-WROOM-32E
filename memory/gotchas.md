# 踩坑记录（git 跟踪，团队共享）

已知问题、行不通的做法和意外情况。每条一行。

格式：`[YYYY-MM-DD] Gotcha: <发生了什么> — Fix: <有效的解决办法>`

<!-- 条目写在下面 -->

[2026-10-26] Gotcha: 板子插在 Windows 上时 WSL 看不到 `/dev/ttyUSB*`，`idf.py flash` 报 "No serial ports found" — Fix: 用 `usbipd list` 按 VID:PID 动态查 BUSID，Windows 侧 `usbipd bind` 后 `usbipd attach --wsl`（需 UAC 提权），BUSID 随插拔变化绝不写死
[2026-10-26] Gotcha: `usbipd attach` 报 "Device busy (exported) ... appears to be used by Windows" — Fix: Windows 侧串口工具（MobaXterm / SSCOM / 串口助手）占着 COM 口，让开发者自行关闭，不要用 `bind --force` 抢占
[2026-10-26] Gotcha: `usbipd list` 里状态是 `Shared` 但 `/dev/ttyUSB*` 不出现 — Fix: 跑一次非提权的 `usbipd attach --wsl --busid <BUSID>` 读错误信息；多半是 WSL 内核缺 `CONFIG_USB_SERIAL_CH341`（CH340）或 `CONFIG_USB_SERIAL_CP210X`（CP210x）
[2026-10-26] Gotcha: 烧录时串口被占用导致失败 — Fix: 烧录前 `tmux kill-session -t esp32-monitor` 并用 `fuser -v /dev/ttyUSB*` 确认无残留进程
[2026-10-26] Gotcha: 烧录成功但日志里没有程序输出，误以为没烧进去 — Fix: monitor 会话持有串口时看不到新输出是正常的；用 `tmux send-keys -t esp32-monitor C-t C-r` 复位后再看启动 banner
[2026-10-26] Gotcha: `idf.py monitor` 前台运行会永远挂住，Claude 无法继续 — Fix: 一律用 tmux 持久会话 `esp32-monitor`，用 `tmux capture-pane` 读日志
[2026-10-26] Gotcha: 用 `cat /dev/ttyUSB0` 裸读串口会抢走端口并打断 monitor 会话 — Fix: 只用 `tmux capture-pane -t esp32-monitor -p -S -200` 读日志
[2026-10-26] Gotcha: 板子实际 8MB flash 但 sdkconfig 配的是 2MB，启动告警 `Detected size(8192k) larger than the size in the binary image header(2048k)` — Fix: 把 `CONFIG_ESPTOOLPY_FLASHSIZE` 改成实际容量后 `fullclean` 重编重烧
[2026-10-26] Gotcha: ESP32 串口上没有 shell，用「发命令等回显」判断程序状态会一直等不到 — Fix: ESP32 是单向日志流，程序是否跑起来看复位后有没有 `ESP-ROM:` / `rst:0x` / `boot: ESP32` banner
[2026-10-26] Gotcha: `idf.py build` 完成后 flash 里仍有旧配置 — Fix: 改过 sdkconfig 或 Kconfig 后必须 `idf.py fullclean` 再 build，避免旧缓存
[2026-10-26] Gotcha: ESP32 连不上下载模式，报 "Wrong boot mode detected (0x13)" 或 "No serial data received" — Fix: 手动进下载模式 —— 按住 BOOT → 短按 EN → 松开 BOOT，立刻重新执行 flash
[2026-10-26] Gotcha: 模板自带的 `pytest_hello_world.py` 跑不了，报 `No module named pytest_embedded_idf` — Fix: ESP-IDF 的 python env（`~/.espressif/python_env/idf6.1_py3.10_env`）默认不装 pytest-embedded 系列包，需要时用 `idf.py -C hello_world pytest` 并先装齐依赖；该测试需板子在线，属非必跑项
[2026-10-26] Gotcha: 分区表里声明了 spiffs 分区，但程序里用 `esp_spiffs_*` / `esp_vfs_spiffs_*` 会链接失败 — Fix: `main/CMakeLists.txt` 的 `idf_component_register()` 需加 `REQUIRES esp_spiffs`（或 `esp_partition` + 手动挂载）；仅声明分区不自动引入组件
[2026-10-26] Gotcha: 在 Claude 的 Bash 工具或 tmux 里直接敲 `idf` 报 `not found` — Fix: `idf` 是 `~/.bashrc` 定义的 shell 函数，只有交互式 shell 才加载；非交互 shell（`$-` 无 `i`）里改用 `. ~/esp/esp-idf/export.sh`，tmux 里用 `bash -i -c 'idf idf.py monitor'`
[2026-10-26] Gotcha: 不知道 I2C 屏的型号和接线引脚时容易瞎猜 — Fix: 写扫描固件，用 `i2c_master_probe()` 遍历 0x08~0x77，并依次试多组候选引脚组合（SDA21/SCL22 是经典 ESP32 默认），命中后再读特征字节（SSD1306/SH1106 返回连续 0x44）
[2026-10-26] Gotcha: `idf.py create`（实际 action 名是 `create-project`）要求当前目录已是 ESP-IDF 项目，仓库根不是时会报 "CMakeLists.txt not found in project directory" — Fix: 手工复现它内部四步：复制 `$IDF_PATH/tools/templates/sample_project` → 把 `main/main.c` 改名为 `<项目名>.c` → 把两个 CMakeLists.txt 里的 `main` 替换成项目名
[2026-10-26] Gotcha: 组件管理器下载的 `managed_components/` 达 275MB，若项目没有 .gitignore 会被提交进仓库 — Fix: 在仓库根 .gitignore 加 `managed_components/`（`dependencies.lock` 要提交，它锁定组件版本）
[2026-10-26] Gotcha: ESP-IDF v6.1 的 I2C 旧驱动接口 `driver/i2c.h`（`i2c_driver_install`）已被移除 — Fix: 用新接口 `driver/i2c_master.h`：`i2c_new_master_bus()` → `i2c_master_bus_add_device()` → `i2c_master_transmit/receive/probe`
[2026-10-26] Gotcha: WSL 实例重启后 `/dev/ttyUSB0` 消失，但 `usbipd list` 里设备仍显示 Shared — Fix: 重新 `usbipd attach --wsl --busid <BUSID>`（需 UAC 提权），无需重新 bind
