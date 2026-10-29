# temp_sensors —— 多路 NTC 温度采集

读 6 路 NTC 的温度，供 `zone_ctrl` 做加热判定。

## 硬件

| 温室 | 通道 | GPIO | ADC1 通道 | 继电器 GPIO |
|------|------|------|------|------|
| 1 | 1 | 36 | ADC1_CH0 | 13 |
| 2 | 2 | 39 | ADC1_CH3 | 14 |
| 3 | 3 | 34 | ADC1_CH6 | 27 |
| 4 | 4 | 35 | ADC1_CH7 | 17 |
| 5 | 5 | 32 | ADC1_CH4 | 18 |
| 6 | 6 | 33 | ADC1_CH5 | 19 |

通道序号 = 温室序号，与继电器通道一一对应。

NTC 型号 B395010K（R25 = 10kΩ，B = 3950K），分压上拉 Rp 暂按 10kΩ 假定。

```
3V3 ── Rp(10k) ── ADC ── NTC ── GND
V = VCC * R_ntc / (Rp + R_ntc)
```

## 对外接口

```c
esp_err_t temp_sensors_init(void);          /* 配置 ADC1 与 6 个通道 */
int      temp_sensors_read(float *out, int max);  /* 读各路温度（℃），返回写入路数 */
```

`temp_sensors_read` 单路失败不影响其它路，失败的那路填 `-99` 表示无效。

## 依赖

`esp_adc`（ADC oneshot + eFuse 校准）。不依赖任何项目内组件。

## 关键约束

- **必须用 ADC1**：ADC2 与 WiFi 射频共用，WiFi 工作时读不了。GPIO34~39 也因此不能当继电器用。
- **当前是模拟模式**：`TEMP_SENSOR_SIMULATE`（在 `temp_sensors.c` 里）默认为 `1`，
  电路还没画出来，引脚是浮空的，真实读数没有意义。模拟值 = 每路基准值
  （`22.0 + 1.3 × 序号` ℃）+ 分钟级漂移 + ±0.5℃ 抖动。
  **电路做好后把它改成 `0` 即切回真实采样**，只需核对 `PULLUP_OHMS` 与 NTC 的 B 值。
- **eFuse 校准失败不报错**：降级成未校准的粗略换算（12dB 量程按 3100mV 近似）继续工作。
- **无效值用 `-99`** 表示，不要用 0 —— 0℃ 是合法温度。

## 相关文件

| 文件 | 内容 |
|------|------|
| `temp_sensors.c` | 实现：通道表、模拟/真实两条路径 |
| `include/temp_sensors.h` | 对外接口与 `TEMP_SENSOR_COUNT` |
