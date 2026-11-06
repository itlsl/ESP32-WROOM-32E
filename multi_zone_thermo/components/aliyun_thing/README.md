# aliyun_thing —— 物模型映射层

只做翻译：**`zone_ctrl` / `scheduler` ⇄ ALINK JSON**。

本组件不持有任何温控状态，也不直接碰继电器。设备侧的唯一状态源是 `zone_ctrl`，
定时表在 `scheduler`，这里只是把它们的当前值打包成云端认识的格式，或把云端下发的
值写回去。

## 物模型属性表

**可写（云端 → 设备）**

| 标识符 | 类型 | 落到哪 |
|--------|------|--------|
| `targetTemp` | float | `zone_ctrl_set_target()` |
| `powerSwitch` | bool | `zone_ctrl_set_power()` |
| `mode` | int | `zone_ctrl_set_mode()` |
| `maxTarget` | float | `zone_ctrl_set_max_target()` |
| `enabledMask` | int | `zone_ctrl_set_enabled_mask()` |
| `manual1`~`manual6` | int | `zone_ctrl_set_manual()`，`0` 自动 `1` 强制加热 `2` 强制断开 |
| `hystAuto` | float | `zone_ctrl_set_hysteresis(ZONE_MODE_AUTO, v)` |
| `hystHeat` | float | `zone_ctrl_set_hysteresis(ZONE_MODE_HEAT, v)` |
| `hystEco` | float | `zone_ctrl_set_hysteresis(ZONE_MODE_ECO, v)` |
| `schedule` | array\<struct\> | `scheduler_replace_all()` |
| `authPwd` | text | 云端认证：口令的 SHA-256，**只用来比对，不写进任何状态** |

**只读（设备 → 云端）**

| 标识符 | 类型 | 来源 |
|--------|------|------|
| `temp1`~`temp6` | float | `zone_ctrl_get(i)->current` |
| `heater1`~`heater6` | bool | `zone_ctrl_get(i)->heating` |
| `manual1`~`manual6` | int | `zone_ctrl_get_manual(i)`（可写属性也要回读） |
| `hystAuto` / `hystHeat` / `hystEco` | float | `zone_ctrl_get_hysteresis()`（可写属性也要回读） |
| `schedule` | array\<struct\> | `scheduler_get_tasks()` |
| `authOk` | bool | 本次开机是否已通过云端认证 |
| `authSeq` | int | 云端认证尝试序号，每次尝试（成功或失败）加一 |

## 为什么 heater 和 manual 要分开

如果把 `heater` 做成**可写**的布尔量，会出现读写打架：

```
App 写 heater3 = false      「这路别加热了」
  → 设备把它当成「交回自动」
  → 温度低于目标，继电器照样吸合
  → 设备回读 heater3 = true
  → App 发现自己的写没生效，又发一次 false …
```

拆成两个属性就没有这个问题：

- `heater` = **继电器实际吸合状态**（只读，设备说的实话）
- `manual` = **手动接管指令**（可写，`0` 自动 / `1` 强制加热 / `2` 强制断开）

`manual` 的三态正好对应 `zone_ctrl` 里已有的 `zone_manual_t`，不需要新增状态。

## `schedule` 的 struct 字段

| 字段 | 类型 | 对应 `sched_task_t` |
|------|------|-------------------|
| `enable` | bool | `enabled` |
| `hour` | int | `hour` |
| `minute` | int | `minute` |
| `second` | int | `second` |
| `days` | int | `days`（星期位掩码，bit0=周日） |
| `on` | bool | `on`（true=到点开机） |

云端下发的是**一整张表**，所以是整体覆盖而不是逐条增量。`scheduler_replace_all()`
先整体校验，有一条不合法就整批拒绝 —— 宁可让云端显示「设置失败」重发，
也不能让一半生效一半不生效。

## 上行打包

每 5 秒一次，**所有属性打包成一条 ALINK JSON**：

```json
{"id":"1","version":"1.0","method":"thing.property.post","params":{ ... }}
```

不要一个属性一条 —— 阿里云对单设备上报有频率限制，23 个属性拆开发就是 23 次。

**读数无效（`< -50℃`，传感器没接好）时不上报该通道**。报个 -50 会让云端曲线出现
莫名其妙的尖峰；少报一个属性，云端就保留上一次的读数。

## 下行处理

设备订阅整个 `/thing/` 命名空间（不同版本的阿里云文档下行 topic 路径不一致，
通配订阅一次兜住全部），靠报文里的 `method` 字段区分：

| `method` | 处理 |
|----------|------|
| `thing.property.set` | 写进 `zone_ctrl` / `scheduler`，然后回读上报 |
| 无 `method` 且含 `params` | 是自己上报的回声，忽略 |

**回读用请求里的同一个 id**，云端才认这次设置「已生效」。只改不报的话，
云端会把属性显示成「设置未生效」。

## 对外接口

| 函数 | 用途 |
|------|------|
| `aliyun_thing_init()` | 注册云端下行回调 |
| `aliyun_thing_report()` | 上报一次全部属性 |
| `aliyun_thing_set_digest_checker(fn)` | 注册口令哈希校验回调（口令的持有方是 `web_server`） |
| `aliyun_thing_cloud_auth_reset()` | 作废本次开机的认证（改了管理口令时调） |
| `aliyun_thing_cloud_gate_enabled()` | 门禁是否已启用 |

## 云端认证（`authPwd` / `authOk`）

小程序走的是阿里云 OpenAPI，**不经过设备的网页**，所以网页那套登录对它无效 ——
拿到 RAM AK 的人可以直接改目标温度，等于把加热器交出去。

机制：小程序把设备管理口令的 **SHA-256** 当作 `authPwd` 属性下发，设备拿它跟
NVS（`mzt_auth` / `pwd`）里存的那个哈希比对：

| 比对结果 | 设备做什么 |
|----------|-----------|
| 一致 | 记「本次开机已认证」，回读 `authOk=1`，本次开机内放行云端下发 |
| 不一致 | 整条报文拒绝，回读 `authOk=0`，小程序提示密码错误、重新输入 |

口令哈希与网页登录用的是**同一个值**，所以小程序的密码和网页的密码天然一致，
不需要维护两份。

### 三条约定

1. **`authPwd` 绝不上报**。一旦回显，AK 持有者一次 `QueryDevicePropertyStatus`
   就把口令哈希拿走了 —— 那它就是一把能开门的钥匙，门禁等于没有。
   认证结果用另一个只读属性 `authOk` 表达。
2. **口令的哈希由 `web_server` 持有**（它才是口令的存储方）。本组件不碰口令，
   只在 `web_server` 启动时注册一个校验回调。
3. **门禁在第一次认证成功之后才启用**，并持久化到 NVS（`mzt_cloud` / `gate`）。
   这样云端物模型还没发布 `authPwd` 属性时，设备行为跟以前完全一样，
   不会把用户堵死 —— 而且重启后门禁依然生效，光靠「重启设备」绕不过去。

### `authPwd` 回显随机串：让小程序分得清「这次的结果」

认证成功时 `authOk=1` 会**留在云端**。下次有人输错密码时，设备回话还没到
（约 200ms），小程序读快照读到的就是上次留下的旧值 1 —— 会把「密码错误」
当成「登录成功」（「随便输什么密码都能登录」就是这么来的）。

光靠「结果变了没」判断也不可靠：阿里云的属性入库比 MQTT 投递慢一拍，
基准值可能落后一次尝试，上一次尝试的报文这时才落地。

所以小程序下发的是 `"<随机串>:<口令哈希>"`，设备把结果**连着随机串**报回去
（`authPwd` 回读值变成 `"<随机串>:ok"` 或 `"<随机串>:fail"`）。
小程序只认领带自己随机串的那一条 —— 这才是这次尝试的可靠结果。

**哈希绝不回显**：`authPwd` 的回读值里只有随机串和 ok/fail，没有口令哈希。
（实测：快照里 `authPwd` 的 Value 是 `"tok123:ok"`，不含哈希。）

### 认证的有效期

认证状态在内存里，**设备重启即失效**；小程序启动时用本地存的哈希静默重认证，
用户不用重复输。改了管理口令会作废认证（`web_auth_change_password()` 会调
`aliyun_thing_cloud_auth_reset()`），小程序必须用新口令重新认证。

## 依赖

- `aliyun_mqtt` —— 连接与收发
- `zone_ctrl` —— 温控状态（唯一真源）
- `scheduler` —— 定时表
- `cjson` —— 报文解析
