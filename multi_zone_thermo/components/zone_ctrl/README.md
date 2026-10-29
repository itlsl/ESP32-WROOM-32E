# zone_ctrl —— 多路温控状态机

**整机温度、目标温度、加热状态、模式、开关的唯一真源。**

网页和巴法云 APP 都能改设置，两处各存一份必然不一致，所以全部收敛到这一个组件：
`web_server` 与 `bemfa_mqtt` 只读它的状态、改设置时调它的 setter。

## 温控规则

- **判据**：当前温度 < 目标温度 → 继电器吸合加热；≥ 目标温度 → 断开。**没有回差**。
- **整机一个目标温度**：6 路共用，不是每路各自一个（与巴法云 010 温控器主题同语义）。
- **模式**：来自巴法云 010 主题，`0` 自动 / `2` 制冷 / `3` 制热 / `4` 通风 / `5` 节能。
  设备**只能加热**，所以只有「自动」和「制热」允许加热，其余模式一律停止全部加热。
- **上电即开机**：`zone_ctrl_init()` 后 `power = true`，低于目标温度的通道立刻吸合继电器。
  只有巴法云下发 `off` 时才关掉。
- **目标温度只取整数**：网页与 APP 两条设置路径必须得到同一个值。

## 对外接口

```c
esp_err_t zone_ctrl_init(void);
void     zone_ctrl_update(const float *temps, int n);  /* 灌温度 → 判定 → 驱动继电器 */

void     zone_ctrl_set_target(float target);  /* 整机目标温度 */
float    zone_ctrl_get_target(void);
void     zone_ctrl_set_mode(int mode);
int      zone_ctrl_get_mode(void);
void     zone_ctrl_set_power(bool on);         /* 整机总开关 */
bool     zone_ctrl_get_power(void);

const zone_ctrl_state_t *zone_ctrl_get(int zone);  /* 某路的实测温度与加热状态 */
```

`zone_ctrl_update` 每 2 秒调一次（见 `main` 的 `SENSOR_SAMPLE_INTERVAL_MS`）。

## 依赖

`relay`。**不依赖任何框架组件** —— 核心逻辑保持纯粹，不引入 WiFi / HTTP / MQTT。

## 关键约束

- **加热状态由本组件判定，不由继电器回读**：`relay_get()` 只用于日志核对，
  判定依据永远是「实测温度 vs 目标温度」。
- **`zone_ctrl_set_power(false)` 会立刻断开全部继电器**，不等下一次 `zone_ctrl_update`。
- **模式不认识的取值**：只按「自动 / 制热」放行加热，其余一律停止加热，
  非法值等同于不加热（安全默认）。

## 相关文件

| 文件 | 内容 |
|------|------|
| `zone_ctrl.c` | 实现：状态机与加热判定 |
| `include/zone_ctrl.h` | 对外接口、模式码常量、`zone_ctrl_state_t` |
