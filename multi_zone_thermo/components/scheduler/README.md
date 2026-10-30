# scheduler —— 定时任务与网络对时

**到点自动开关整机温控。** 语义与巴法云 APP 的「定时设置」一致：
定时内容只有「打开设备 / 关闭设备」两种，重复方式是每天或指定星期，精度到秒。

设备本身没有 RTC，时间来自 **SNTP**（北京时间 UTC+8）。
**没对上时间之前定时任务一律不执行** —— 宁可不做，也不能在错误的时间上误动作。

## 定时任务

| 字段 | 含义 |
|------|------|
| `on` | true=到点开机，false=到点关机 |
| `hour` / `minute` / `second` | 触发时刻（0~23 / 0~59 / 0~59） |
| `days` | 星期位掩码：bit0=周日 … bit6=周六，`SCHED_DAILY`(0x7F)=每天 |
| `enabled` | 是否启用 |
| `cloud_id` | 巴法云那边这条任务的 ID；**0 = 还没推上云端**，同步时受保护不会被删 |

最多 8 条（`SCHED_MAX_TASKS`），超出返回 `ESP_ERR_NO_MEM`。

**触发动作是整机开关**（`zone_ctrl_set_power()`），不是单路继电器：
6 路共用一个目标温度，整机开关是最符合温控语义的动作。
触发后整机状态会在 1 秒内经 `sync_state_to_cloud()` 同步到巴法云，APP 上的开关跟着变。

## 对外接口

```c
esp_err_t scheduler_init(void);        /* 恢复 NVS 里的任务 + 起每秒一次的检查任务 */
void      scheduler_time_start(void);  /* 联网后发起 SNTP 对时 */
bool      scheduler_time_valid(void);  /* 时间是否已对上（网页用它提示用户） */
void      scheduler_get_time(int *year, int *mon, int *day,
                             int *hour, int *min, int *sec);

int       scheduler_get_tasks(sched_task_t *out, int max);
esp_err_t scheduler_add_task(const sched_task_t *task);
esp_err_t scheduler_remove_task(int index);
esp_err_t scheduler_set_enabled(int index, bool enabled);
esp_err_t scheduler_update_task(int index, const sched_task_t *task);  /* 整条覆盖（同步用） */
```

网页的 `/api/timer/*` **不直接调本组件的增删改**，而是走 `bemfa_timer` ——
它负责先把改动推到巴法云，云端成功后才落到本地任务表，保证网页与 APP 两端一致。
本组件的增删改接口是给 `bemfa_timer` 与同步逻辑用的。

## 触发判定

每秒检查一次，三个条件同时满足才触发：

1. 时间已对上（`s_time_synced` 且系统时间不是 1970 年）
2. 星期命中（`days & (1 << tm.tm_wday)`）
3. 时分秒完全相等

`tm_wday` 的 0=周日 正好对应 `SCHED_DAY_SUN`(bit0)，位序不用转换。

**防重复触发**：每条任务记住上次触发的 `time_t` 秒值，同一秒内被检查到多次也只触发一次。

## 配置存哪儿

| 项 | 位置 | 掉电后 |
|----|------|--------|
| 定时任务 | 静态变量 + **NVS**（命名空间 `mzt_sched`、键 `tasks`） | **恢复上次设定** |
| SNTP 同步状态 / 上次触发时刻 | 静态变量 | 重新对时、重新计时 |

NVS 里读回来的任务会做合法性校验（时/分/秒范围、星期掩码不为 0 且不越界），
任何一条不合法就整份作废回空表 —— 宁可没有定时，也不能乱动作。
blob 长度与结构体大小不一致（旧固件写下的）同样按「没有记录」处理。

## 依赖

`esp_netif`（SNTP）+ `nvs_flash` + `zone_ctrl`（触发动作）。
对时逻辑不依赖 WiFi / HTTP / MQTT —— 只依赖「有人调了 `scheduler_time_start()`」。

## 关键约束

- **时区固定北京时间**：`TZ=CST-8`（TZ 格式是「_std offset」，CST-8 表示快 8 小时）。
  改 `setenv("TZ", ...)` 的值就能切时区，注意符号方向。
- **SNTP 服务器数量受 `CONFIG_LWIP_SNTP_MAX_SERVERS` 限制**，默认只有 1 台。
  本组件配了 2 台（`ntp.aliyun.com` + `cn.pool.ntp.org`）做容错，
  因此 `sdkconfig` 里把它调到了 2 —— 不改就会编译不过（数组越界）。
- **`scheduler_time_start()` 必须在拿到 IP 之后调用**，否则 SNTP 连不上。
  重连时重复调用是安全的（内部有 `s_sntp_started` 保护，不会重复初始化）。
- **触发精度受检查周期限制**：检查任务是 1 秒一次，所以误差最大 1 秒。
- **定时到点关机后不会自己开机**：要恢复加热得去主面板、APP 或定时任务里重新打开
  （与巴法云 APP 的行为一致）。
- **定时的开关会写 NVS**：整机开关本来就是持久化设定，定时触发后重启仍保持关机状态。
- **任务表有互斥锁**：网页处理器（经 `bemfa_timer`）与每秒检查任务会同时访问任务表，
  `scheduler_get_tasks` / `add` / `remove` / `set_enabled` / `update` 全部加锁。
  `check_tasks` 先在锁内挑出到点的任务，再在锁外执行 ——
  `zone_ctrl_set_power()` 要写 NVS，放在锁里会把网页处理器堵住。
- **`cloud_id` 是同步的锚点**：云端定时有 ID、本地没有，而 `addTime` 推完不回 ID，
  只能推完再拉一次列表按内容认领。没有 `cloud_id` 的任务会在下一轮同步补推。

## 相关文件

| 文件 | 内容 |
|------|------|
| `scheduler.c` | 实现：NVS 持久化、SNTP 对时、每秒检查与触发 |
| `include/scheduler.h` | 对外接口、任务结构体、星期位常量 |
