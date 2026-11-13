# factory_reset —— 长按 BOOT 键恢复出厂

管理口令只以 SHA-256 哈希存在 NVS 里，忘了就再也进不去网页。
设备上除了 BOOT 键没有别的物理开关，所以这条组件提供那条兜底通道：
**开机后长按 BOOT（GPIO0）8 秒**，网页会弹出确认框，用户可以只恢复初始口令，
也可以完整恢复出厂设置。网页那部分在 `components/web_server/`。

## 对外接口

```c
esp_err_t factory_reset_init(void);      /* 配 GPIO0 + 起监测任务 */
bool      factory_reset_pending(void);    /* 长按是否已触发、还在等确认 */
void      factory_reset_clear_pending(void);
esp_err_t factory_reset_apply(void);     /* 执行完整恢复出厂 + 安排重启 */
```

`factory_reset_init()` 由 `web_server_start()` 调用（与 `web_auth_init()` 同样式），
所以 `main/` 不需要改。

## 恢复出厂清了什么

| 命名空间 | 键 | 内容 | 恢复出厂时 |
|----------|-----|------|-----------|
| `mzt_ctrl` | `state` | 目标温度、上限、模式、整机开关 | 擦 |
| `mzt_ctrl` | `zones` | 启用的温室掩码 | 擦 |
| `mzt_ctrl` | `hyst` | 各模式回差 | 擦 |
| `mzt_sched` | `tasks` | 定时任务表 | 擦 |
| `mzt_wifi` | `cred` | WiFi 凭据 | 擦（走 `wifi_prov_clear_credentials()`） |
| `mzt_auth` | `pwd` / `def` | 管理口令 | 不在这里 —— 归 `web_auth` 管 |

**终端接入配置不受影响**：接入密钥在 Kconfig（编译期）里，不在 NVS 中，
恢复出厂动不了它 —— 擦完重启，设备照样能连上终端。

擦完之后各组件的 `init()` 会自己回默认值，所以重启就够了，不需要给每个组件加 reset 接口。

## 三个坑

改动时别踩回去：

1. **检测必须放在系统启动之后。** 「上电时按住 BOOT」是下载模式 ——
   芯片复位时采样到 GPIO0 为低就不跑应用，程序根本没机会执行。
   所以是「开机后按住 8 秒」，不是「上电时按住」。

2. **确认之后不能立刻重启。** GPIO0 是 strapping 引脚，复位瞬间为低会进下载模式，
   `esp_restart()` 也是一次复位 —— 按着 BOOT 重启，设备就再也起不来了。
   所以要等 BOOT 松开再复位（本组件 `boot_task()` 里处理）。

3. **清 WiFi 凭据不能只擦自己那份。** `esp_wifi` 自己也往 flash 里存了一份 STA 配置，
   不一起清掉的话，下次启动 `wifi_prov_start()` 会把它当成「官方 BLE 配网存的」
   收编回来，设备照样连上旧网络，等于没清。
   所以要走 `wifi_prov_clear_credentials()`，它连 `esp_wifi_restore()` 一起做。

## 安全模型

- 触发标志**只有物理长按 8 秒才能置位** —— 必须有人站在设备旁边。
- 标志 **60 秒后自动失效**（`FACTORY_RESET_CONFIRM_MS`），过期要重新长按。
- 网页端的执行接口**免登录** —— 它就是「忘了密码」的救命通道，要登录就自相矛盾了。
  安全性靠上面那条物理触发，不靠登录。

## 依赖

`esp_driver_gpio` / `esp_wifi` / `esp_timer` / `nvs_flash` / `wifi_prov`。
