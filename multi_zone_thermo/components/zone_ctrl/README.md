# zone_ctrl —— 多路温控状态机

**整机温度、目标温度、加热状态、模式、开关的唯一真源。**

网页和云端 App 都能改设置，两处各存一份必然不一致，所以全部收敛到这一个组件：
`web_server` 与 `aliyun_thing` 只读它的状态、改设置时调它的 setter。

## 温控规则

- **判据（带回差）**：低于「目标温度 − 模式回差」才开始加热，加热到目标温度才停止；
  两者之间保持上一次的状态，避免在阈值附近来回吸合。
  **回差由用户设置**（网页设置页 / 小程序设置页，0~10℃，精度 0.1℃），
  默认自动 1℃ / 制热 0.5℃ / 节能 2℃。
  例：目标 27℃、自动模式、回差 1℃ → 低于 26℃ 升温，到 27℃ 断开，掉回 26℃ 再升温。
- **读数无效一律不加热**：温度低于 `ZONE_TEMP_INVALID`（-50℃）视为无效
  （传感器没接好、采样失败），该路不吸合继电器 —— 宁可不加热，
  也不能拿一个错误温度去动作。无效值也不会往云端上报，屏幕显示 `--`。
- **整机一个目标温度**：6 路共用，不是每路各自一个（与云端物模型同语义）。
- **模式**：来自物模型 mode 属性，`0` 自动 / `2` 制冷 / `3` 制热 / `4` 通风 / `5` 节能。
  设备**只能加热**，所以只有「自动」「制热」「节能」允许加热，其余模式一律停止全部加热。
  三种可加热模式的差别只在起始阈值：自动落后 1℃、制热落后 0.5℃、节能落后 2℃。
- **出厂默认是关机**：`zone_ctrl_init()` 在没有 NVS 历史记录时把 `power` 置为 `false`，
  低于目标温度的通道不会自动吸合继电器。要开机得在网页上打开开关，或云端下发。
  这条只影响「没有历史设定」的设备（新设备、恢复出厂设置之后）；
  已有 NVS 记录的设备仍然读回上次存的开关状态。
  **默认不能是开机**：恢复出厂设置往往发生在没人看着的时候，
  开机 + 目标 25℃ 就等于让设备自己烧起来。
- **目标温度只取整数**：网页与 APP 两条设置路径必须得到同一个值。
- **目标温度不得超过 `s_max_target`**：`zone_ctrl_set_target()` 内部统一截断，
  网页和 APP 都从这一个口进，上限因此对两边同时生效。
- **上限本身限制在 0~100℃**（默认 40℃），调低到当前目标以下时目标一起降下来。
- **未启用的温室等于不存在**：继电器强制断开，手动接管被解除，也不参与云端上报、
  屏幕轮播和主面板显示。温度照常采样（`/debug` 页仍能看到读数），只是不动作。

## 对外接口

```c
esp_err_t zone_ctrl_init(void);
void     zone_ctrl_update(const float *temps, int n);  /* 灌温度 → 判定 → 驱动继电器 */

void     zone_ctrl_set_target(float target);  /* 整机目标温度（超过上限自动截断） */
float    zone_ctrl_get_target(void);

void     zone_ctrl_set_max_target(float max); /* 目标温度上限（设置页可调） */
float    zone_ctrl_get_max_target(void);
void     zone_ctrl_set_mode(int mode);
int      zone_ctrl_get_mode(void);
void     zone_ctrl_set_hysteresis(int mode, float hyst);  /* 模式回差（℃） */
float    zone_ctrl_get_hysteresis(int mode);
void     zone_ctrl_set_power(bool on);         /* 整机总开关 */
bool     zone_ctrl_get_power(void);

const zone_ctrl_state_t *zone_ctrl_get(int zone);  /* 某路的实测温度与加热状态 */

void     zone_ctrl_set_enabled_mask(uint32_t mask);  /* 启用哪些温室（设置页用） */
uint32_t zone_ctrl_get_enabled_mask(void);
bool     zone_ctrl_is_enabled(int zone);

void        zone_ctrl_set_manual(int zone, zone_manual_t mode);  /* 手动接管该路继电器 */
zone_manual_t zone_ctrl_get_manual(int zone);
```

`mask` 是位掩码：bit0~bit5 对应温室 1~6，`ZONE_ALL_MASK` = 六路全启用，`0` = 一个都不用。

`zone_ctrl_update` 每 2 秒调一次（见 `main` 的 `SENSOR_SAMPLE_INTERVAL_MS`）。

## 手动接管（调试用）

网页 `/debug` 页面可以逐路手动开关加热继电器，用来验证接线与继电器本身。

| 状态 | 含义 |
|------|------|
| `ZONE_MANUAL_AUTO` | 跟随温控逻辑（默认） |
| `ZONE_MANUAL_ON` | 强制吸合加热 |
| `ZONE_MANUAL_OFF` | 强制断开 |

- 接管期间该路**不受温度判定、模式、整机总开关**的控制（整机关机后仍保持吸合）。
- 手动状态**不写 NVS**，重启后自动回到温控逻辑 —— 加热器不该被永久强制打开。
- **重新打开整机温控（`zone_ctrl_set_power()` 的「关→开」跳变）会清掉全部手动接管**：
  开温控就等于交回温控控制，否则那些路会一直按调试状态走，温度到了也不停。
  （`/debug` 页本身不提供「恢复自动」按钮，靠这条路退出调试。）
- 状态放在本组件而不是 web 层：温控判定每 2 秒刷一次继电器，
  手动状态放外面会被立刻覆盖掉。

## 配置存哪儿

| 项 | 位置 | 掉电后 |
|----|------|--------|
| 目标温度 / 目标温度上限 / 模式 / 总开关 | 静态变量 + **NVS**（命名空间 `mzt_ctrl`、键 `state`） | **恢复上次设定** |
| 各模式回差 | 静态变量 + **NVS**（同命名空间、键 `hyst`，3 个 float 的 blob） | **恢复上次设定** |
| 启用的温室掩码 | 静态变量 + **NVS**（同命名空间、键 `zones`，u8） | **恢复上次勾选** |
| 各路实测温度 / 加热状态 | 静态变量 | 重新采样 |
| 各路手动接管状态 | 静态变量 | 回到自动（不落盘） |

四个设定项在 setter 里**立刻落盘**（`nvs_set_blob` + `nvs_commit`），所以改完就断电也不会丢。
各模式回差同样立刻落盘，但**单独用 `hyst` 键**：塞进 `ctrl_store_t` 会改 blob 尺寸，
长度校验判旧数据非法，老设备一升级目标温度 / 模式 / 开关就全丢了。
NVS 里读回来的值会做合法性校验（模式码、温度范围），不合法就丢弃并用默认值。
`ctrl_store_t` 增加 `max_target` 字段后旧固件写下的 blob 长度不匹配，
升级后第一次启动会读失败、回默认值（目标 25℃、上限 40℃），之后正常保存。

「恢复出厂设置」就是把这三个键（`state` / `zones` / `hyst`）从 NVS 里删掉，
重启后 `zone_ctrl_init()` 自然回默认值（目标 25℃、上限 40℃、自动模式、**关机**、六路全启用）。
擦除由 `components/factory_reset/` 负责。

**启用掩码故意单独放一个键，不塞进 `ctrl_store_t`**：加字段会改 blob 尺寸，
长度校验判旧数据非法，老设备一升级用户的温度/模式/开关设定就全丢了。
独立键没有这个问题 —— 没有 `zones` 键就当六路全启用。

## 依赖

`relay` + `nvs_flash`。核心逻辑（温度判定）不引入 WiFi / HTTP / MQTT；
NVS 只在 setter 与初始化时碰一次。

## 关键约束

- **加热状态由本组件判定，不由继电器回读**：`relay_get()` 只用于日志核对，
  判定依据永远是「实测温度 vs 目标温度」。
- **「未启用」的判断排在手动接管之前**：停用一路时，即使调试期强制开着，
  `zone_ctrl_set_enabled_mask()` 也会当场断电，`zone_ctrl_update()` 每轮再兜一次。
  `zone_ctrl_set_manual()` 对未启用的路直接忽略并打日志，不允许调试时点着它。
- **`zone_ctrl_set_power(false)` 会立刻断开全部继电器**，不等下一次 `zone_ctrl_update`。
  手动接管为「强制开」的路会保持吸合 —— 手动接管优先于整机开关。
- **`zone_ctrl_set_power(true)` 在「关→开」跳变时清掉手动接管**：这是退出调试的唯一
  内置路径（`/debug` 页面没有「恢复自动」按钮）。清掉后不在这里动继电器，
  该不该加热由下一次 `zone_ctrl_update`（2 秒内）判定。
- **模式不认识的取值**：只按「自动 / 制热 / 节能」放行加热，其余一律停止加热，
  非法值等同于不加热（安全默认）。
- **NVS 必须在 `zone_ctrl_init()` 里自己初始化**：本组件跑在 `wifi_prov` 之前，
  那边的 `nvs_flash_init()` 还没执行。重复调用 `nvs_flash_init()` 是安全的。
- **NVS 写失败只记日志不报错**：持久化是锦上添花，不能因为 flash 写失败就让温控跑不起来。

## 相关文件

| 文件 | 内容 |
|------|------|
| `zone_ctrl.c` | 实现：状态机、加热判定、NVS 持久化 |
| `include/zone_ctrl.h` | 对外接口、模式码常量、`zone_ctrl_state_t` |
