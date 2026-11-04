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

**只读（设备 → 云端）**

| 标识符 | 类型 | 来源 |
|--------|------|------|
| `temp1`~`temp6` | float | `zone_ctrl_get(i)->current` |
| `heater1`~`heater6` | bool | `zone_ctrl_get(i)->heating` |
| `manual1`~`manual6` | int | `zone_ctrl_get_manual(i)`（可写属性也要回读） |
| `hystAuto` / `hystHeat` / `hystEco` | float | `zone_ctrl_get_hysteresis()`（可写属性也要回读） |
| `schedule` | array\<struct\> | `scheduler_get_tasks()` |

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

## 依赖

- `aliyun_mqtt` —— 连接与收发
- `zone_ctrl` —— 温控状态（唯一真源）
- `scheduler` —— 定时表
- `cjson` —— 报文解析
