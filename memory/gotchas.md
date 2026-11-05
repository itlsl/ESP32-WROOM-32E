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
[2026-10-26] Gotcha: 手机和 Windows 都扫不到 ESP32 的 SoftAP 热点，但日志显示「SoftAP 已开启」且 DHCP server 正常 — Fix: **信道拥挤**。ESP32 经典款 SoftAP 的 beacon 在拥挤信道丢失率高，会出现「确实在广播但谁都收不到」。实测 ch1 有 3 个热点时扫不到，换到 ch6 立刻可见。配网热点的信道要按现场扫描结果挑空闲信道
[2026-10-26] Gotcha: 官方 BLE 配网启动后 SoftAP 消失了，WiFi 模式变成 STA — Fix: `network_provisioning` 的 BLE scheme 里 `.wifi_mode` 硬编码为 `WIFI_MODE_STA`（且无公开 API 可改），启动时会覆盖模式。**必须先启动 BLE 配网、再开 SoftAP**（顺序反了 AP 会被关掉）
[2026-10-26] Gotcha: ESP32 既扫不到任何 WiFi 热点、自己的 SoftAP 也没人能扫到（双向都瞎） — Fix: NVS 里的 WiFi 校准数据（PHY cal）损坏。`python -m esptool --chip esp32 --port <port> erase_flash` 整片擦除后恢复正常。**改过分区表后必须擦 flash**，否则旧 NVS 数据错位
[2026-10-26] Gotcha: 配网页面在配网模式下打不开（192.168.4.1 无响应） — Fix: 别把 `web_server_start()` 放在「已连上路由器」的回调里 —— 配网时恰恰还没连上。HTTP 服务要在启动时就起来，页面内容按连接状态切换
[2026-10-26] Gotcha: 新版 `espressif/mqtt` 组件里没有 `esp_mqtt_client.h`，只有 `mqtt_client.h`；且 `esp_mqtt_client_register_events` 变成了 `esp_mqtt_client_register_event`（一次注册一个事件） — Fix: include 改 `mqtt_client.h`；默认 `CONFIG_MQTT_PROTOCOL_5=n` 即 MQTT 3.1.1（巴法云只支持 3.1.1）；**自建组件不要也叫 mqtt_client**，否则头文件与该组件的 `mqtt_client.h` 撞名，编译器会优先命中自己的头，导致所有 esp_mqtt_* 类型未定义
[2026-10-26] Gotcha: `network_prov_mgr_start_provisioning()` 需要 4 个参数 `(security, sec_params, service_name, service_key)`；`NETWORK_PROV_SECURITY_1` 宏被 Kconfig 包着，默认不编译 — Fix: 补 `CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1=y`（v2 默认已开）
[2026-10-26] Gotcha: IDF v6 的 WiFi 扫描 API 变了：`wifi_ap_entry_t` 改为 `wifi_ap_record_t`（字段 `primary_channel` 改为 `primary`）；`esp_wifi_scan_get_ap_num()` 要传 `uint16_t *`，`esp_wifi_scan_get_ap_records()` 变成 `(uint16_t *number, wifi_ap_record_t *records)`，不再需要 ap_ids 数组 — Fix: 按新签名改写扫描代码
[2026-10-26] Gotcha: 配网页面提交 WiFi 密码后设备连不上（日志 reason=201 握手超时），但密码明明是对的 — Fix: **服务端漏了 URL 解码**。前端 `encodeURIComponent` 会把密码里的特殊字符编码成 `%XX`，服务端必须解码（`%XX`→字符、`+`→空格），否则密码错误
[2026-10-26] Gotcha: STA 反复连接重试期间调用 `esp_wifi_scan_start()` 返回 `ESP_ERR_WIFI_STATE` — Fix: 扫描要放在配网模式（APSTA 且不连 STA）下做；连续失败 3 次后自动退回配网模式即可恢复扫描
[2026-10-27] Gotcha: 目标热点在 Windows 手机上能扫到、ESP32 的扫描列表里却没有 — Fix: **频段问题**。用 `netsh wlan show networks mode=bssid` 看「波段/频道」，ESP32 经典款只支持 2.4GHz，5GHz（如 ch149/802.11ax）永远扫不到。Windows 列表里的 5G 网络要逐条核对波段。另外 ESP32 不支持 WPA3-SAE，路由器若是 WPA3-only 同样连不上，需改成 WPA2 或 WPA2/WPA3 混合
[2026-10-27] Gotcha: 扫描接口 `/api/scan` 前端永远拿到空列表 — Fix: **结果交付竞态**。handler 里写成「没在扫描就立刻启动新扫描」会让刚完成的扫描被下一次 GET 立刻重启，结果永远传不出去。要加一个 `s_scan_has_result` 标志：扫描完置位，结果被取走后才清零，只有「既没在扫、也没待取结果」时才发起新扫描
[2026-10-27] Gotcha: `A stack overflow in task xxx has been detected` — Fix: `wifi_ap_record_t` 一条约 120 字节，32 条就 4KB，放在 FreeRTOS 任务栈（默认 4096）上必爆。ESP-IDF 的 httpd 任务栈同样是 4KB，handler 里的 3KB JSON 缓冲也会爆。大数组统一放文件级 static，任务栈只放小变量
[2026-10-27] Gotcha: 手机连上配网热点后不会自动打开配网页面 — Fix: IDF v6 已移除 `esp_captive_portal` 组件，改用 httpd 通配路由自己做劫持：注册 `.uri = "/*"` 的 GET/HEAD handler，对所有未注册路径回 `302 Location: http://192.168.4.1/`（httpd 需 `cfg.uri_match_fn = httpd_uri_match_wildcard`）。iOS 探测到 302 后会弹「此 Wi-Fi 需要登录」，用户点一下就落到配网页（iOS 不允许完全无感自动跳转）
[2026-10-27] Gotcha: 配网成功瞬间手机就从配网页面掉线，看不到成功页 — Fix: ESP32 一拿到 IP 就 `ap_stop()` 关掉 SoftAP，手机还连着它就断线了。改成延迟关闭（延迟任务里再关 AP，给成功页 + 跳转留出时间）
[2026-10-27] Gotcha: 手机连上配网热点后系统不弹配网页面，只弹「无法访问互联网」 — Fix: captive portal 探测要**先解析域名**（captive.apple.com）再发 HTTP 请求，AP 上没有 DNS 服务器时请求根本发不出去，httpd 的 302 永远不会被触发。完整做法两步：① `esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns)` 让 DHCP 把 DNS 下发成 192.168.4.1（底层走 `dhcps_dns_setserver_by_type`）；② 自己起 UDP/53 服务器，把所有 A 查询应答成 192.168.4.1。**必须绑定到 192.168.4.1 而不是 0.0.0.0**，否则会连设备自己连上路由器后的域名解析一起劫持（巴法云域名就解析不了了）。IDF v6 没有内置 DNS 服务器（v5 的 `esp_captive_portal` 组件已被移除），得自己用 lwip socket 实现
[2026-10-27] Gotcha: 巴法云 MQTT 连上了但数据没上到云端，日志还显示「上报成功」 — Fix: 三个根因叠加：① ClientID 必须是私钥不是主题名；② broker 对 QoS 1 的 PUBLISH **从不回 PUBACK**，客户端会把它当未确认消息反复重发，30 秒后 `DELETE_EXPIRED` 丢弃 —— 上报一律用 QoS 0；③ `<主题名>/up` 才是「仅数据展示」通道，发 `<主题名>` 或 `<主题名>/set` 会被推给订阅 `<主题名>` 的设备（自收自发）
[2026-10-27] Gotcha: 新版 `espressif/mqtt` 的 `esp_mqtt_client_publish()` 返回值被当成 `esp_err_t` 判断 — Fix: 该 API 返回 **int**：≥0 是消息 ID（成功），-1 失败，-2 outbox 满。把它当 esp_err_t 判 `!= ESP_OK` 会把每次成功上报都误报成失败（`esp_err_to_name` 对正数显示 "ERROR"）
[2026-10-27] Gotcha: 巴法云 broker 的订阅权限很窄 — Fix: 只允许订阅**精确主题名**，通配符 `xxx/#` 和 `xxx/up` 都返回 SUBACK 0x80（denied）；非私钥的 ClientID 直接 CONNACK 5（not authorised）。所以外部观察端只能用同一个私钥订阅，会顶掉设备连接
[2026-10-27] Gotcha: 巴法云 broker 按账号校验主题，订阅不在账号里的主题被拒 — Fix: 订阅账号内主题 SUBACK 返回 0（允许），订阅外来主题返回 128（拒绝）；通配符 `xxx/#` 与 `xxx/up` 也拒绝。用同一私钥向账号内的其他主题 publish 正常，CLI 观察端必须用同一个私钥（会顶掉设备连接）
[2026-10-27] Gotcha: 网页仪表盘只显示 2 个温区、且 MQTT 状态永远是「未连接」 — Fix: 温区行原本硬编码在 HTML 里（改 ZONE_COUNT 不会生效），改成由 JS 按 `/api/status` 返回的 zones 数组动态生成；`"mqtt":%s` 原来直接写死 "false"，改成 `bemfa_mqtt_is_connected()`（web_server 需 REQUIRES bemfa_mqtt）
[2026-10-27] Gotcha: `components/` 下新建组件后主组件要显式 REQUIRES 才能 include 其头文件 — Fix: `idf_component_register(... REQUIRES temp_sensors)`；新组件本身也要声明依赖（如 esp_adc）
[2026-10-27] Gotcha: 巴法云 APP 里温度显示 0℃，但云端其实收到了数据 — Fix: **004 传感器类型的数据格式是 `#温度#湿度#开关#光照#pm2.5#心率`**，只传温度也要写成 `#22.5`（前面的 # 不能省）；我们发的是 `t1=22.5`（那是 010 温控器的格式），云端原样存下但 APP 解析不到温度字段 → 显示 0。格式表见 https://cloud.bemfa.com/docs/src/speaker_mall.html
[2026-10-27] Gotcha: 巴法云设备在 APP 里显示离线 — Fix: 巴法云**靠「订阅主题」判定在线**，只 publish 不订阅的设备 online 恒为 false。设备要连同各数据主题一起订阅（订阅 `/app` 后缀则不占用在线状态，供 App/小程序用）
[2026-10-27] Gotcha: 查不到巴法云设备数据 — Fix: `apis.bemfa.com/va/getmsg?uid=&topic=&type=1` 对 MQTT 主题恒返回 `data:null`（只对 TCP 类型有效）；要查 MQTT 主题用 `apis.bemfa.com/vb/api/v2/groupTopic?openID=<私钥>&type=1`，返回每个主题的 `msg`（最后一条数据）、`online`、`deviceType`
[2026-10-27] Gotcha: 巴法云 010 温控器的消息格式官方无文档，实测抓包得出 — Fix: 与空调 005 同构：**`on#模式#温度` / `off`**（关机只有 3 字节，无后续字段）。模式码 `0`=自动 `2`=制冷 `3`=制热 `4`=通风 `5`=节能。温度是**绝对值**（APP 的 ± 按钮改的就是这个字段），不是增量。**上行下行同构**：设备回发 `on#3#31` 能让 APP 切到制热图标。**只有 3 个字段被解析**（发 `on#3#31#41` 时 APP 两处温度位都显示 31，第 4 字段被忽略）；且 010 卡片**只有一个温度字段**，「当前温度」大数字和「目标温度」行显示的是同一个值，要分开显示实测/目标温度得另配 004 传感器主题
[2026-10-27] Gotcha: 巴法云 APP 的设备卡片状态（开关/模式/温度）完全由「云端该主题最后一条消息」决定 — Fix: 调试 APP 渲染时保持云端只有一条消息（依次发探针，每个数值取不同值便于分辨），配合 `apis.bemfa.com/vb/api/v2/groupTopic?openID=<私钥>&type=1` 确认云端当前存的是哪条
[2026-10-27] Gotcha: 低电平触发的继电器模块在 ESP32 复位/上电瞬间可能误吸合 — Fix: ESP32 复位时 GPIO 是浮空输入，低电平触发模块会误吸合。要么在模块上加上拉电阻（10kΩ 到 3V3），要么改用高电平触发模块并取消 `CONFIG_MZT_RELAY_ACTIVE_LOW`。软件侧只能保证「初始化后立刻置为断开」，管不了复位瞬间
[2026-10-27] Gotcha: 巴法云 APP 下发的温度初值是 0（还没设过） — Fix: 收到 `on#0#0` 这类目标温度为 0 的报文时，只更新开关和模式，**不覆盖**已有目标温度，否则用户一点开关就把网页设的温度清零导致设备停加热
[2026-10-28] Gotcha: u8g2 的 `u8g2_DrawCircle()` / `u8g2_DrawDisc()` 第 5 个参数是**象限掩码**不是开关，传 0 什么都不画 — Fix: 画完整的圆/实心圆要传 `U8G2_DRAW_ALL`(0x0F)。传 0 时函数静默什么都不画，加热指示灯完全不显示，日志和代码都看不出异常
[2026-10-28] Gotcha: u8g2 字体名里的数字**不等于数字字高** — Fix: `10x20` 的数字实际只有 13px 高，`ncenB24` 才是 25px。挑字号必须上设备量（`u8g2_GetFontAscent` / `u8g2_GetStrWidth`）再对比，字体族里相邻两档常差 6~7px、没有中间号时就得换族（logisoso22 正好落在 ncenB18 与 ncenB24 之间）
[2026-10-28] Gotcha: WiFi 断开后设备再也连不回路由器（网络恢复也上不了网） — Fix: 见 decisions.md 同日决策：取消「连续失败 N 次就转配网模式」、配网模式下继续重连、补充 `IP_EVENT_STA_LOST_IP`、`bemfa_mqtt_start()` 改幂等
[2026-10-28] Gotcha: `esp_wifi_connect()` 在连接中/已连接时返回 `ESP_ERR_WIFI_CONN` / `ESP_ERR_WIFI_STATE`，不是故障 — Fix: 重连循环里把这两个错误码当正常跳过，不要打警告，否则日志全是误报
[2026-10-28] Gotcha: ESP32 已连着路由器时也能扫描，但**同一时刻只能有一轮扫描** — Fix: 两个任务同时调 `esp_wifi_scan_start()`，后一个会失败，扫描结果变成空列表（网页上表现为「扫不到任何热点」）。调试用的扫描任务（`wifi_diag`）每次开机都扫，会和网页的 `/api/scan` 撞车 —— 已把 `wifi_diag` 整个删掉
[2026-10-28] Gotcha: `esp_wifi_set_config()` 在 STA 已连接时调用，新配置要断开重连后才生效 — Fix: 改连别的 WiFi 必须先 `esp_wifi_disconnect()` 再 `set_config()` 再 `connect()`；且断开与改配置之间要留 300 ms，否则重连任务会抢跑、用旧 SSID 连回去
[2026-10-28] Gotcha: HTTP 响应发出前就断开 WiFi，浏览器会收到「连接被重置」而不是响应 — Fix: 切换 WiFi 时先延时 1.5 秒（让 handler 把响应写完）再断开；网页侧提交后不再跳转，改为提示用户看设备屏幕上的新 IP
[2026-10-28] Gotcha: httpd 路由条数超过 `max_uri_handlers` 会让设备**启动即崩溃重启循环** — Fix: `httpd_config_t.max_uri_handlers` 默认只有 8~10 条，注册第 11 条时返回 `ESP_ERR_HTTPD_HANDLERS_FULL`，而 `web_server_start()` 用的是 `ESP_ERROR_CHECK` → `abort()` → 复位 → 再注册失败 → 死循环（串口日志刷 `abort() was called`，web 端口起不来）。加路由时同步调大该值（现为 16），并把 `ESP_ERROR_CHECK` 换成显式返回错误
[2026-10-28] Gotcha: Kconfig 的 bool 关闭后 `CONFIG_` 宏是**未定义**而不是 0 — Fix: `#if CONFIG_MZT_RELAY_ACTIVE_LOW` 在取消勾选后会编译报错 "undeclared"。改用 `#ifdef CONFIG_MZT_RELAY_ACTIVE_LOW` 再转成本地 0/1 宏
[2026-10-29] Gotcha: 重连失败会**反复触发 `WIFI_EVENT_STA_DISCONNECTED`**，若每次都刷新「本次断网起始时刻」，则宽限期永远走不满 —— Fix: 断网时间戳只在 `s_disconnected_at == 0`（本次断网第一次）时打，拿到 IP 才清零。否则「断网 N 秒后开备用热点」这种兜底逻辑一次都不会触发（曾经写好但从未生效，误以为是网络没断）
[2026-10-29] Gotcha: `esp_wifi_set_mode()` 在 STA **正在连接**时返回 `ESP_ERR_WIFI_CONN` — Fix: 开备用热点的时机正好可能撞上正在进行的重连，用 `ESP_ERROR_CHECK` 会直接 abort 复位。`ap_start()/ap_stop()` 改成返回 bool + 记日志；开热点前先 `esp_wifi_disconnect()` 并延时 200 ms 让驱动退出 connecting 状态
[2026-10-29] Gotcha: `esp_wifi_sta_get_connect_info()` 在 IDF v6 不存在 — Fix: 用 `esp_wifi_sta_get_ap_info(&rec)`，返回 `ESP_OK` 表示 STA 已关联上 AP（哪怕还没拿到 IP）。用它判断「网络其实已经回来了」，避免刚连上就又被开热点再断一次
[2026-10-29] Gotcha: GitHub 不可达时 IDF component manager 每次 cmake configure 都失败（u8g2 是 git 源依赖）— Fix: `git_client.py` 里「最多每分钟 fetch 一次」的判断看的是裸仓库的 `FETCH_HEAD` mtime，把该文件 mtime 推到未来即可跳过联网；裸仓库在 `~/.cache/Espressif/ComponentManager/b_git_*`，组件文件可用 `git --git-dir=<裸仓库> archive <commit> | tar -x -C managed_components/<组件>` 离线解出，再按 `dependencies.lock` 里的 hash 写回 `.component_hash`，manager 就会认为已安装而不再下载
[2026-10-29] Gotcha: `main/bemfa_key.h`（巴法云私钥，gitignore 内）丢失会导致编译报 `bemfa_key.h: No such file or directory` — Fix: 该文件在历史提交 4220287 里存过一次，用 `git show 4220287:multi_zone_thermo/main/bemfa_key.h > multi_zone_thermo/main/bemfa_key.h` 恢复到工作区（不进索引，.gitignore 继续挡着；全程不查看内容）
[2026-10-29] Gotcha: 巴法云 010 主题的上行报文**必须带全字段**，只报一个字段会把 APP 里的开关和模式一起抹掉 — Fix: 巴法云是「整条数据覆盖存下来」，先试的 `t1=设定温度` 覆盖掉云端原有的开关/模式，APP 上的温控器直接显示成「关闭」（用户实测发现）。改成回传 APP 自己下发的那套格式（开机 `on#<模式>#<目标温度>`、关机 `off`）后正常。另外 `/up` 后缀只更新云端数据、不推给订阅者，用它才不会自收自发
[2026-10-29] Gotcha: lwIP 的 socket 总数默认只有 10 个（`CONFIG_LWIP_MAX_SOCKETS`），httpd 监听 1 个 + 每个连接 1 个 + MQTT 1 个 + captive DNS 1 个，连接一多就 `httpd_accept_conn: error in accept (23)`（EMFILE），新连接被拒，页面看着像「网站打不开」 — Fix: `CONFIG_LWIP_MAX_SOCKETS` 调到 32（sdkconfig 与 sdkconfig.defaults 都要改），同时把 httpd 的 `cfg.max_open_sockets` 收到 4（面板是单页面轮询，4 个够用），把 socket 留给 MQTT 和 captive DNS
[2026-10-29] Gotcha: 巴法云 010 主题的**关机报文只发 `off`** 会把云端里的设定温度一起抹掉，APP 上变成 0℃ — Fix: 关机也带全字段（`off#<模式>#<目标温度>`）。另外收到 `on#模式#0` 说明 APP 那边没有设定值（多半是之前关机时被清空），此时不能采纳这个 0，要强制补发一次当前状态把 APP 显示纠正回来
[2026-10-29] Gotcha: esp_http_server 开了 `httpd_uri_match_wildcard` 后，通配路由（斜杠星号）会**抢走**注册在它后面的所有具体路径 —— Fix: 具体路径必须排在通配路由**前面**。httpd 的路由查找是「按注册顺序取第一条命中的」，不是「最精确优先」。加新路由时注意插入位置
[2026-10-29] Gotcha: 固件更新后**浏览器缓存的旧 HTML 仍在执行旧脚本** —— 表现为「点了没反应」「跳到旧页面」「按钮错位」，服务端日志完全看不出异常（请求正常发出，只是页面是旧的）— Fix: 所有 HTML 响应带 `Cache-Control: no-store, no-cache, must-revalidate`（本项目统一走 `send_page()`）。另：httpd 自带的请求日志是 DEBUG 级，而本项目 `CONFIG_LOG_MAXIMUM_LEVEL=3`（INFO），`esp_log_level_set()` 救不回来 —— 编译期就被裁掉了，要看请求日志只能在每个 handler 里自己打（带 Referer 才能定位是哪个页面发起的）
[2026-10-29] Gotcha: 前端 `zones` 数组下标是 0-based，而接口的温室编号从 1 开始 —— 差一位会同时产生两种故障：编号 0 被后端当非法值拒绝（400），编号 1~5 则**错位控制相邻的温室**。症状是「点自动没反应、点别的路乱动」— Fix: 前端传 `i+1`；后端对 0 单独处理成「全部路」
[2026-10-31] Gotcha: 阿里云 MQTT 控制台给的 `"passwd"` 是**签名结果**（带 timestamp，会过期），不是 DeviceSecret，固件里没法当密码用 — Fix: 固件必须拿 DeviceSecret 自己算 `HMAC-SHA256(deviceSecret, "clientId<pk>.<dn>deviceName<dn>productKey<pk>timestamp<ts>")` 的小写 hex，每次重连重新算（签名带时间戳）
[2026-10-31] Gotcha: ESP-IDF v6.1 的 mbedTLS 4.x 移除了 `mbedtls_md_hmac()`，`mbedtls_md_setup()` 的 hmac 参数必须填 0，`mbedtls_md_hmac_*` 是私有 API（被 `MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS` 守卫） — Fix: 用 PSA：`psa_import_key()` 导入 `PSA_KEY_TYPE_HMAC` 易失密钥 → `psa_mac_compute()` → `psa_destroy_key()`；PSA 子系统由 IDF 启动时自动初始化
[2026-10-31] Gotcha: `esp_timer_get_time()` 返回的是**微秒**，当成毫秒用时重试间隔会缩小 1000 倍（5 秒变 5 毫秒，日志刷屏） — Fix: 常量按微秒写，变量名带 `_us` 后缀
[2026-10-31] Gotcha: 在 `app_main` 的调用链里放 `char buf[4096]` 会**栈溢出**（`CONFIG_ESP_MAIN_TASK_STACK_SIZE=3584`），表现为后续 malloc 时 `Guru Meditation Error ... LoadProhibited` in `tlsf_block_size_max`，堆元数据被踩 — Fix: 大缓冲改 `static`（单线程调用点）或减小尺寸；跨任务使用的 static 缓冲要加 mutex
[2026-10-31] Gotcha: 组件管理器缓存里的 `managed_components/espressif__mqtt` 残缺（只剩 test/，缺 `.component_hash`），构建报 "File .component_hash ... does not exist" — Fix: 把残缺目录移走（别 rm -rf），让构建时重新解压；`dependencies.lock` 会按锁定版本恢复

[2026-11-05] Gotcha: `httpd_resp_set_hdr()` 只存指针、**不拷贝字符串** —— 传栈上局部变量当 Cookie 值，函数返回后缓冲就失效，浏览器收到的 `Set-Cookie` 是空的（而且没有任何报错） — Fix: 这种缓冲一律用 `static`，或者干脆传字符串字面量
[2026-11-05] Gotcha: 阿里云 IoT 的 broker 用私有根证书「Aliyun IoT Root CA」，不在 Mozilla 公共根证书库里 —— 直接挂 `esp_crt_bundle_attach()` 会在握手时报 `No matching trusted root certificate found`（TCP 和 TLS 握手都成功了，只在校验证书这步挂） — Fix: 写自己的挂载函数，先挂默认包再额外挂阿里云的中间 CA（`CN=Aliyun`，从 `openssl s_client -showcerts` 取）当信任锚；用 `mbedtls_ssl_conf_ca_chain()` 直接设
[2026-11-05] Gotcha: IDF 证书包的校验是**从链顶往下**查的，只把中间 CA 放进 `CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE` 没用 —— 它查的是「未信任链的第一环的签发者」是不是在包里，也就是要**根证书** — Fix: 别走证书包那条路，用自己的挂载函数把中间 CA 当信任锚
[2026-11-05] Gotcha: `json_escape()` 越界写 —— `snprintf` 截断时返回的是「本应写入的长度」，控制字符展开成 `\uXXXX` 是 6 个字节却只按 1 字节推进偏移，最后 `dst[o] = '\0'` 写到了缓冲外（64 字节缓冲 + 11 个控制字符即触发，恶意 SSID 可利用） — Fix: 每个分支按实际要写的字节数算边界（转义 2、控制字符 7、普通 2），并用 `snprintf` 的返回值裁剪
[2026-11-05] Gotcha: 宏定义里放多行 `/* */` 注释，行拼接（反斜杠续行）会让注释吞掉后面的字符串字面量，编译报 `expected identifier or '(' before string constant` — Fix: 注释写在宏外面，宏体内只放字符串
[2026-11-05] Gotcha: 阿里云 TLS 模式的 `securemode` 写进 clientId 并参与签名 —— 改端口或改 `USE_TLS` 而忘了改 `SECUREMODE`，broker 会直接拒连接（CONNACK 4），看起来像「签名错了」 — Fix: 端口、`USE_TLS`、`SECUREMODE` 三个必须一起改

[2026-11-05] Gotcha: 页面内嵌的 JS 是用 C 字符串拼出来的，编译器不检查 JS 语法 —— 把 `;});` 和 `.catch(...)` 分成两行拼，拼出来是 `;});.catch(`，分号切断 Promise 链，`.catch` 变成以点开头的非法语句，整段 `<script>` 抛 `SyntaxError` **完全不执行**，症状是「按钮点了没反应」，且**服务端日志里连请求都没有**（JS 根本没跑，请求没发出去），极易误判成网络问题或后端拒绝 — Fix: 改完页面跑 `components/web_server/tools/check_page_js.py`（`node --check` 逐段验语法）；排查这类「点了没反应」时先看设备日志里有没有对应请求，没有就是前端 JS 没执行，不是后端问题
[2026-11-05] Gotcha: 微信小程序里 `require('./secret.js')` 指向一个**不存在**的文件（密钥文件被 gitignore，新克隆仓库没有）会在**启动阶段**抛错 —— `app.js` 的 `onLaunch` 里 require 配置，抛错 = App 根本没注册成功，于是所有页面都报 `Page "pages/index/index" has not been registered yet` —— 看着像 `app.json` 的页面路径写错了，其实是启动崩了，排查方向会被带偏 — Fix: `config/index.js` 用 try/catch 兜住，缺文件按「未配置 AccessKey」处理，程序照常启动；`secret.example.js` 的值留空字符串（留占位文字会被误判成已配置，拿占位符去签名只得到看不懂的报错）
[2026-11-05] Gotcha: 微信小程序里 `require('./某个新增文件.js')` **运行时找不到**，即使文件明明在磁盘上 —— 开发者工具在编译期扫描 `require()` 生成「模块表」，运行时的 `require` 只查这张表。新增文件在 WSL 路径（9p 协议）下收不到文件变更事件 → 增量编译不重扫依赖图 → 模块表里没有它 → `module 'xxx.js' is not defined`。用 `try { require(...) } catch {}` 兜住只能让程序不崩，**文件仍然拿不到**（`try` 块内的 require 一样读不到）。可靠解法：密钥之类必须存在的东西改存 `wx.storage`，或者在开发者工具里「清缓存 → 全部清除」强制重扫依赖图
[2026-11-05] Gotcha: ESP32 的 **GPIO0（BOOT 键）是 strapping 引脚**，复位瞬间的电平决定启动方式 —— 为低就进下载模式、应用根本不跑 — 两个方向都会踩：(1) 「上电时按住 BOOT」= 直接进下载模式，任何「长按 BOOT 触发某功能」的方案都必须是**开机之后**再按；(2) **按着 BOOT 键时不能复位** —— `esp_restart()` 也是一次复位，GPIO0 仍为低 → 复位后进下载模式，设备再也起不来。所以恢复出厂后要等 BOOT 松开（还要确认松开后 1 秒内没被再按）才复位
[2026-11-05] Gotcha: 擦 WiFi 凭据**只擦 `mzt_wifi/cred` 是不够的** —— `esp_wifi` 自己也在 flash 里存了一份 STA 配置，`wifi_prov_start()` 会把它当成「官方 BLE 配网存的」**收编**回来（`creds_load()` 失败就回退到 `esp_wifi_get_config()`），设备照样连上旧网络，等于没清 — Fix: 连 `esp_wifi_restore()` 一起做（由 `wifi_prov_clear_credentials()` 封装）
[2026-11-05] Gotcha: 给 C 字符串里的 HTML 注入一段公共内容时，注入点要用 `strstr(page, "</body>")` 找**第一个**出现位置 —— 页面里若在注释或字符串中出现 `</body>` 会插错地方；全部 12 个页面的结尾都是 `"</script></body></html>"`，插在 `</body>` 前最稳 — Fix: `send_page()` 里统一注入，别每个页面各写一遍
[2026-11-05] Gotcha: 往页面里**注入**一段公共 CSS 时，用了各页面已有的通用类名（`.warn` / `.sec` / `.show`）会被页面样式盖掉 —— 登录页的 `.warn` 是橙色提示条的样式（`color:#8a6d00`），会把按钮的字染成深黄；**配网页的 `.warn` 干脆是 `display:none`**，那个页面上按钮直接消失；定时页的 `.sec` 还带 padding 和 border-bottom。而且 `send_page()` 注入的 `<style>` 在文档里排在页面 `<style>` 之后，同优先级时它赢，所以改页面样式会连锁影响注入内容 — Fix: 注入的样式一律用带前缀的独立类名（`frmsk` / `frbox` / `frwarn` / `frsec`），并把按钮的 `background` / `color` / `font-size` / `display` 全部显式写全，别指望继承
