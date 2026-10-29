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
[2026-10-26] Decision: 连续 5 次连接失败自动回退到配网模式（**已被 2026-10-28 的决策取代**） — Reason: 旧密码过期或路由器改名时，设备不该永久离线；自动退回配网模式让用户能重新配置
[2026-10-26] Decision: 重连退避放到独立的 FreeRTOS 任务，不在事件回调里阻塞 — Reason: 在 `WIFI_EVENT_STA_DISCONNECTED` 回调里 `vTaskDelay` 会卡住整个 esp_event 循环，最长 16 秒
[2026-10-27] Decision: 巴法云 MQTT 的 ClientID 改用「私钥」而非主题名（此前决策「只需主题名作为 ClientID」有误） — Reason: 巴法云靠 ClientID 识别设备，官方要求 ClientID = 控制台私钥；用主题名会被拒。同时 broker 只认私钥作 ClientID，其他 ClientID 一律 `not authorised`
[2026-10-27] Decision: 巴法云私钥不入库，放在 `multi_zone_thermo/main/bemfa_key.h` 并加进 .gitignore — Reason: sdkconfig 是 git 跟踪的团队共享配置，把私钥写进去等于提交凭据（违反仓库规则「绝不提交凭据」）；Kconfig 里只放主题名/服务器/端口这类非敏感项
[2026-10-27] Decision: 巴法云上报发布到 `<主题名>/up` 且用 QoS 0；设备订阅 `<主题名>` 收下发 — Reason: 实测 `/up` 只更新云端数据展示、不推给订阅者（无自收自发），而 `/set` 与普通主题都会推给订阅 `<主题名>` 的设备；broker 对 QoS 1 的 PUBLISH 从不回 PUBACK，客户端会反复重发直到消息过期丢弃
[2026-10-27] Decision: 6 路 NTC 各自对应一个巴法云主题，映射 GPIO 34/35/32/33/36/39 → CH1~CH6（主题名在 Kconfig 里配置） — Reason: 巴法云一个私钥可对应多个主题，按账号校验主题白名单（实测：账号内主题 SUBACK 0 通过，账号外主题 SUBACK 0x80 拒绝）；一个主题一个传感器通道，与巴法云控制台的「传感器」类型一一对应
[2026-10-27] Decision: NTC 用 B395010K（R25=10kΩ、B=3950K），分压上拉先按 10kΩ 假定 — Reason: 硬件电路还没画，先假定上拉 10kΩ（与 R25 相同，25℃ 时 ADC 约 1.65V），换算函数 `ntc_mv_to_temp()` 独立封装，原理图确定后只改 `PULLUP_OHMS` 与 B 值
[2026-10-27] Decision: 电路未就绪期间用模拟温度（`TEMP_SENSOR_SIMULATE=1`），ADC 采样代码路径保留 — Reason: 引脚浮空时真实读数毫无意义；模拟值带分钟级漂移与抖动便于观察上报链路，电路画好后把宏改成 0 即切回真实采样，不用改其他代码
[2026-10-27] Decision: 6 个 004 传感器主题按 `#温度` 格式上报，并订阅这些主题 — Reason: 004 传感器的官方数据格式是 `#温度#湿度#...`，只传温度时也要带开头的 #，否则 APP 显示 0℃；另外巴法云靠订阅判定设备在线，传感器主题也要订阅才会显示在线
[2026-10-27] Decision: 010 温控器主题作「整机总控」，温控状态机独立成 `components/zone_ctrl` — Reason: APP 的一个卡片对应一个主题，无法在一个卡片里选 6 路中的哪一路；所以 010 = 整机总开关 + 模式 + 一个目标温度（APP 设定后套用到 6 路），6 路实测温度各由 004 传感器卡片展示。模式映射：只有「自动(0)」和「制热(3)」允许加热，制冷(2)/节能(5)/通风(4)/off 一律停止全部加热（设备只能加热）
[2026-10-27] Decision: 温度/目标温度/加热状态的唯一真源放在 `zone_ctrl`，web_server 只读不存 — Reason: APP 和网页都能改目标温度，两处各存一份必然不一致；依赖方向 web_server → zone_ctrl（外层依赖内层）
[2026-10-27] Decision: 巴法云 010 温控器主题**只订阅不回报** — Reason: 010 是 APP → 设备的**纯下行通道**，用户在里面设的预设温度就是最终值。设备往回 publish 会把 APP 里用户刚设的值覆盖掉（实测：用户设 30，设备上报后 APP 变成 0）。数据展示交给 6 个 004 传感器主题
[2026-10-27] Decision: OLED 改为「单温区大屏 + 3 秒轮播」布局（**已被 2026-10-28 的决策取代**） — Reason: 6 个温区同时用 5x7 小字横排，实际温度太小看不清。改为顶行显示 IP+WiFi 名（WiFi 名截前 6 字母加省略号）、左三分之一显示预设温度（7x14 字体）、右三分之二显示实际温度（10x20 字体）并跟随加热状态，每 3 秒轮播到下一温区；底行用 M/H 单字母表示 MQTT 已连 / HTTP 服务已开
[2026-10-28] Decision: OLED 改为「5 行 3 列网格」布局：行1 = WiFi 名（前 6 字母 + …）+ IP；行2-4 左 1/3 = 预设温度（SET 标签 + 数值居中），右 2/3 = 实际温度（Z1 标签左上 + 加热圆点 + 大字数值靠右下角）；行5 = MQTT/HTTP 字母 + 六路加热方块（黑底反白 = 正在加热） — Reason: 0.96 寸 128×64 排 6 路横排小字看不清；分成网格后每块都有独立空间。实际温度每 5 秒轮播到下一温区并**定格**该值，5 秒内屏幕不再变化，方便用户看清
[2026-10-28] Decision: 所有温度一律取整数显示并带 ℃ 单位，预设温度的下发值也取整（`zone_ctrl` 里 `lroundf`） — Reason: u8g2 内置字体没有 ° 字形，用小圆圈 + 字母 C 代替；小数位在小屏上占地方又看不清，APP 下发的温度也统一成整数避免两条路径不一致
[2026-10-28] Decision: WiFi 断线后**无限**退避重连（1→2→4→8→16→30 秒封顶），不再因连续失败而放弃；配网模式下也照常重连 — Reason: 断网是常态（路由器重启、ISP 抖动）。旧实现连续失败 3 次（退避窗口仅 1+2+4=7 秒）就转入配网模式，而 `retry_task` 里 `if (s_provisioning) continue` 会直接停掉重连 —— 路由器恢复后设备永远上不了网（实测 2026-10-27 故障的真因）。实测断网 17 秒后设备自动重新拿到 IP 并重连巴法云
[2026-10-28] Decision: 连续断网超过 3 分钟才开 SoftAP 作为「密码被改 / 路由器改名」的人工兜底，且**不停止** STA 重连 — Reason: 既要保证临时断网能自动回网，又要留一条人工恢复通道；路由器一恢复就自动关 AP 并切回 STA
[2026-10-28] Decision: 新增 `IP_EVENT_STA_LOST_IP` 处理，主动 `esp_wifi_disconnect()` 让重连流程重走一遍 — Reason: 链路可能还在但 DHCP 租约没了，这种情况下不会触发 STA_DISCONNECTED，不处理就永远拿不到 IP
[2026-10-28] Decision: `bemfa_mqtt_start()` 改为幂等，已在运行直接返回 — Reason: WiFi 重连会再次调用它，而它每次都 `esp_mqtt_client_init()` 新建客户端 → 旧客户端任务泄漏，且两个相同 ClientID 的连接会被 broker 互相踢下线。MQTT 组件自带 10 秒重连，重连后自动重新订阅即可
[2026-10-28] Decision: 主面板加「切换 WiFi」按钮（`/wifi-setup` 复用配网页面，`/wifi-cancel` 返回），支持已联网时改连别的 WiFi — Reason: 之前只有配网模式（SoftAP）下能改 WiFi，设备一旦联网就没有入口了。切换必然导致设备离开当前路由器、浏览器断开，这是物理限制，所以提交后页面提示「请查看设备屏幕上的新 IP」
[2026-10-28] Decision: 新凭据「先试后存」—— 新网络真的连上了才写进 NVS，20 秒没连上自动回滚到原网络 — Reason: 直接覆盖会把打错的密码写死，设备彻底失联。改为凭据先放内存（待生效），GOT_IP 时才落 NVS；切换场景另有 20 秒看门狗，超时就把 STA 配置改回 NVS 里的原网络
[2026-10-28] Decision: WiFi 断开原因码表按 IDF v6 的 `wifi_event_sta_disconnect_reason_t` 重写 — Reason: 原来用的是旧版 IDF 编号，含义全错（201 在 v6 是「找不到该网络」，旧表写的是「握手超时」；36 是「设备主动离开」，旧表写「未知原因」）。这个文案直接显示在网页上
[2026-10-28] Decision: 网页「温区」改称「温室」；目标温度上移到标题旁**只做显示**（各温室目标一致时显示单值，不一致显示区间），每行只留实时温度与加热状态（加热中=红 / 未加热=蓝，温度数字同色），删掉「待机」 — Reason: 用户要一个总目标温度（与巴法云 010 整机总控同语义），逐行目标在实时数据里是噪音；「待机」对用户无意义，加热与否直接看继电器状态更直观
[2026-10-28] Decision: 继电器改为**高电平触发**（`CONFIG_MZT_RELAY_ACTIVE_LOW` 取消勾选），且 `zone_ctrl` 上电即 `power=true` — Reason: 用户确认加热模块是高电平吸合；加热模块还没接入，需要上电就能看到温控逻辑按「低于目标-回差 → 吸合」动作，网页才有加热中/未加热可看。巴法云下发 off 才关
[2026-10-28] Decision: 取消温控回差，判据简化为「当前温度 < 目标温度 → 加热，≥ 目标温度 → 停止」（`MZT_HYSTERESIS_C` 配置项一并删除） — Reason: 用户明确要求等于目标温度就不加热。回差本是防临界抖动，但实测温度是模拟值、噪声大，回差会让「已达标」判定推迟，网页状态看着不对
[2026-10-28] Decision: 目标温度改为**整机一个**（`zone_ctrl_set_target/get_target`），删除「每路各自目标温度」；网页「温室配置」页改成仿巴法云 APP 温控器卡片（超大目标温度 + 模式/电源/状态三栏 + 整机开关按钮 + 温度 ± + 圆形模式按钮 自动/制热/节能） — Reason: 用户明确「目前逻辑是只有一个目标温度」，各温室目标一致；APP 的 010 温控器主题也是整机一个目标温度，网页与 APP 对齐才不会两处打架。设备只能加热，故不做制冷/通风按钮
[2026-10-29] Decision: 断网 **30 秒**后自动开「备用热点」`multi-zone-thermo`（192.168.4.1），期间**继续重连原网络**，一旦拿到 IP 自动关掉备用热点 — Reason: 用户场景是「路由器密码改了 / SSID 改名了 / 路由器没了」，此时设备永远连不回去，必须留一条人工恢复通道；而临时断网（路由器重启）不该被热点打扰，所以宽限期取 30 秒。备用热点**只开 SoftAP + captive DNS，不启 BLE 配网** —— BLE 那套在「已配网后回退」这条路上从没跑过，而 `network_prov_mgr_*` 用的是 `ESP_ERROR_CHECK`，失败即 abort 复位，风险不值当；用户在这张热点上照样能用网页填新密码。原来的「连续断网 3 分钟开 SoftAP」是死代码，从未触发过（见 gotchas 同日记录）
[2026-10-29] Decision: 全项目注释统一为「模块名 —— 一句话职责」文件头 + 每个函数（含 static）都写 doxygen 风格注释，注释只讲「为什么」不讲「是什么」；同时新增仓库根 `README.md`（多项目总览）与 `multi_zone_thermo/README.md`（本项目完整文档） — Reason: 原注释覆盖不均（relay/web_server 大量函数无注释）、风格不统一、且有过时描述（main 文件头仍写「温度传感器尚未接入」）。注释是给下一个人的说明书，缺了就得靠读代码重新推导。改注释时用「剥掉注释后比对前后代码」的方式自证零逻辑改动
[2026-10-29] Decision: 010 温控器主题由「只订阅不回报」改为**双向** —— 整机状态（开关/模式/目标温度）变化时，设备往 `<010主题>/up` 回传**与 APP 下发同款报文**（开机 `on#<模式>#<目标温度>`、关机 `off`），让 APP 显示跟着网页侧改动一起变 — Reason: 用户要求「任何一端改动，另一端显示必须同步」。2026-10-27 那条「只订阅不回报」作废：当时的问题根源是 APP 与网页各存一份目标温度、互不知情；现在真源已统一到 `zone_ctrl`，把它回传即可。**关键教训：巴法云是把整条数据覆盖存下来的，上行必须带全字段** —— 中途试过只发 `t1=设定温度`，结果云端把开关和模式一起抹掉，APP 上的温控器显示成「关闭」（用户实测发现）。用 APP 自己下发的那套格式最保险，因为云端解析器本来就认识它。为避免回声，收到 APP 指令后设备不再回传同一个值；未连上云时不更新「云端已知值」，连上后自动补发（设备重启后 APP 也不会留旧值）
[2026-10-29] Decision: 温控状态（目标温度/模式/总开关）持久化到 NVS，命名空间 `mzt_ctrl`、键 `state`（一个 blob 存三项），setter 里立刻 `nvs_set_blob` + `nvs_commit` — Reason: 用户选了「掉电保持设定」。写在 `zone_ctrl` 里而不是 `main`/`web_server`，因为它才是这三项的唯一真源。`zone_ctrl_init()` 自己调 `nvs_flash_init()`（本组件跑在 `wifi_prov` 之前，那边还没初始化 NVS；重复调用安全）。从 NVS 读回的值要校验（模式码合法 + 温度在 -10~60），不合法就丢弃用默认值，防止旧固件残留数据把设备卡在奇怪状态。NVS 写失败只记日志，不让温控挂掉
