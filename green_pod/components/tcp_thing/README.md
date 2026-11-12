# tcp_thing —— 终端协议层

把 `zone_ctrl` / `scheduler` 的状态按协议打包上行，把终端下发的指令落到
`zone_ctrl` / `scheduler` 上。传输由 `tcp_client` 负责，本组件只管帧的内容。

契约在终端侧 `greenPod/agent_docs/protocol.md`，**改协议先改那份文档**。

## 职责边界

**温控判定留在设备这一侧**。终端只保证一件事：把「谁、做什么」的命令准确送到
对应的设备。设备上已经有完整的温控状态机（带回差的加热判据、模式规则、启用掩码、
手动接管、参数持久化），终端再做一份判定，两边就会有两套「当前该不该加热」的答案，
迟早打架。

## 上行

| 帧 | 何时发 | 内容 |
|----|--------|------|
| `hello` | 每次连上 | `proto`、`deviceId`、`key` |
| `state` | 每 5 秒 | 全量状态，装在 `p` 对象里 |
| `heartbeat` | 每 10 秒（每 2 次状态上报带一次） | 保活 |
| `cmd_result` | 执行完下行指令 | `ok`、`err`，`id` 原样带回 |

`state` 的字段：

| 字段 | 含义 |
|------|------|
| `targetTemp` / `maxTarget` / `mode` / `powerSwitch` / `enabledMask` | 整机参数 |
| `hystAuto` / `hystHeat` / `hystEco` | 三个模式的回差 |
| `temp1`~`temp6` | 各路温度（℃），无传感器时为 `-50` |
| `heating1`~`heating6` | 继电器**实际吸合状态**，不是指令意图 |
| `manual1`~`manual6` | 单路手动接管（0 自动 / 1 强开 / 2 强关） |
| `schedule` | 整张定时表（≤8 条） |

**温度哨兵是 `-50`**（`ZONE_TEMP_INVALID`），与终端侧 `GP_TEMP_INVALID` 一致。
读数无效时上报哨兵值而**不是跳过该字段** —— 跳过的话终端会保留上一次的读数，
界面上会一直显示旧温度，而不是 `--`。

## 下行

```json
{"t":"cmd","id":"req-7","c":"set_manual","a":{"zone":2,"manual":1}}
```

| 指令码 | 参数 |
|--------|------|
| `set_target` | `{"targetTemp":25.0}` |
| `set_max_target` | `{"maxTarget":40.0}` |
| `set_mode` | `{"mode":3}` |
| `set_power` | `{"powerSwitch":true}` |
| `set_enabled_mask` | `{"enabledMask":63}` |
| `set_hysteresis` | `{"mode":0,"hyst":1.0}` |
| `set_manual` | `{"zone":0,"manual":1}`（zone 从 0 起） |
| `set_schedule` | `{"schedule":[...]}`，整表替换 |

执行完回一条 `cmd_result`，`id` 原样带回，终端靠它匹配挂起的指令。

### 两个宽容点

1. **`"c"` 认字符串也认数字**。终端侧现存的 `command_router.c` 把 `"c"` 写成枚举
   数字，协议文档写的是字符串。这里两种都认，按数字时用一张固定的映射表翻译。
2. **参数包是「谁出现谁生效」**。`apply_params()` 逐个字段看：出现了就改，
   没出现就保持原样。这样终端既可以单独下发一个参数（`set_target` 只带
   `targetTemp`），也可以把多个参数打包在一条指令里下发，两种都能吃下。

### 定时表是整表替换

`set_schedule` 带的是**一整张表**，不是逐条增量。先整体校验，
有一条不合法就整批拒绝 —— 宁可让终端显示「设置失败」重发，
也不能让一半生效一半不生效。

## 设备身份

`deviceId` = `CONFIG_GP_DEVICE_ID_PREFIX` + MAC 地址后 3 字节，例如 `esp32-a1b2c3`。
靠 MAC 区分板子，同一份固件烧到多块板上不会撞号。

接入密钥是 `CONFIG_GP_AUTH_KEY`（Kconfig）。**这是凭据，不要提交进 git** ——
部署时在本地改这个值再编译。留空表示暂不携带密钥（终端侧尚未启用校验时）。

## 对外接口

| 函数 | 语义 |
|------|------|
| `tcp_thing_start()` | 注册回调并启动 TCP 客户端 |
| `tcp_thing_report()` | 上报一次全量状态（并按节奏带心跳） |
| `tcp_thing_is_connected()` | 当前是否已连上终端 |

## 关键约束

- **上行手工拼 JSON，下行才用 cJSON**。上行只是往外发，用 `snprintf` 拼比
  建一整棵 cJSON 树省内存（ESP32 上 httpd + WiFi + BLE 已经占了不少 RAM）。
  下行必须解析，才用 cJSON。
- **缓冲要检查溢出**。`snprintf` 返回的是「本应写入的长度」而不是实际写入的长度，
  直接加到偏移上会让后面的下标越界。`jb_append()` 写不下时标记 overflow 并停手。
- **温度哨兵判定用 `<=`**。哨兵值本身就是 `-50`，用严格小于会把「恰好等于 -50」
  当成有效读数。
- **回执的 `id` 必须原样带回**，不能自己重新生成 —— 终端靠它匹配挂起的指令。

## 依赖

`tcp_client`（传输）、`zone_ctrl`（状态真源）、`scheduler`（定时表）、`cjson`（下行解析）。
