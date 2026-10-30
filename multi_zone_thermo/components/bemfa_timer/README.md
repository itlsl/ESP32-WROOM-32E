# bemfa_timer —— 巴法云定时任务同步

让 **网页端与巴法云 APP 端的定时表始终一致**：一边加了定时另一边跟着出现，
一边删了另一边跟着消失。定时到点执行仍由 `scheduler` 负责，本组件只同步「表」。

## 为什么不能用 MQTT

抓包实测（订阅了控制主题、主题所在命名空间通配、主题下所有子层级三个入口）：

| 操作 | 云端是否下发 MQTT 报文 |
|------|------------------------|
| APP 添加定时 | **无** |
| APP 删除定时 | **无** |
| 定时到点 | ✅ 下发 `on`（2 字节）/ `off`（3 字节）到控制主题 |

定时表存在**巴法云云端**，APP 直接读写那张表；MQTT 通道只负责「到点执行」这一个动作。
所以同步只能走巴法云的定时 HTTP 接口。

## 接口（文档：https://cloud.bemfa.com/docs/src/api_time.html）

| 方法 | 路径 | 用途 |
|------|------|------|
| POST | `/vb/delay/v1/addTime` | 加一条定时 |
| GET | `/vb/delay/v1/timeList` | 拉全部定时 |
| POST | `/vb/delay/v1/deleteTime` | 删一条 |
| POST | `/vb/delay/v1/enableTime` | 启用一条 |
| POST | `/vb/delay/v1/disableTime` | 停用一条 |

请求体公共字段：`openID`（私钥）、`topicID`（控制主题）、`type`（1=MQTT 设备）、`id`（云端定时 ID）。

`addTime` 额外要 `time`（`HH:MM:SS`）、`msg`（`on` / `off`）、`week`（整数数组，0=周日）。

## 对外接口

```c
esp_err_t bemfa_timer_set_credentials(const char *private_key, const char *topic);
void      bemfa_timer_set_online_check(bool (*fn)(void));
esp_err_t bemfa_timer_start(void);
esp_err_t bemfa_timer_add(const sched_task_t *task);
esp_err_t bemfa_timer_remove(int index);
esp_err_t bemfa_timer_set_enabled(int index, bool enabled);
```

`web_server` 的 `/api/timer/*` 三个 handler 调 `bemfa_timer_*`，不直接碰 `scheduler`。

## 同步规则

| 情况 | 处理 |
|------|------|
| web 加定时 | 先 POST `addTime`，再写本地；云端不通报错，本地照样记下（`cloud_id=0`），联网后补推 |
| web 删 / 启停 | 先改云端，**成功后才改本地**；云端失败就整个失败，不让两边分叉 |
| 云端有、本地无 | 补进本地（APP 里加的） |
| 本地有、云端无 | 从本地删掉（APP 里删的） |
| 本地 `cloud_id=0` | 还没推上云端，受保护不会被删，下一轮补推 |

轮询周期 **60 秒**，所以 APP 端的改动最迟 1 分钟内反映到网页。

## 关键约束

- **`addTime` 不返回 ID**：推完之后要再拉一次 `timeList`，按（时间 + 内容 + 星期）认领 ID。
  认领时跳过已被其它本地任务占用的 ID，避免两条本地任务指向同一条云端定时。
- **网页添加时不在请求里认领 ID**：认领要额外发一次 HTTPS。实测设备上一次 HTTPS 约 5.5 秒
  （TLS 握手 3.6 秒，160 MHz 跑 ECDHE + 证书包链校验），两次串起来网页就要等 11 秒。
  所以网页路径 `push_add(..., claim_id=false)` 只发 `addTime` 一条，返回后同步任务
  **立刻在后台**跑一次 `sync_locked()` 把 ID 认领回来（此时网页已经拿到结果，不用再等）。
  代价是那一行最多显示几秒「未同步」。周期间步路径仍走 `claim_id=true`，它不在关键路径上。
- **网页操作比后台操作慢是正常的**：网页要等设备发完 HTTPS 才返回；后台同步不用。
- **补推之后要把新 ID 加进本轮拉下来的云端列表**：否则紧随其后的「云端已删除」检查
  用的是推之前的旧列表，会把刚推上去的定时当场删掉（这个 bug 实际发生过）。
- **所有 HTTPS 请求都在同步任务里发，不能在 httpd 处理器里发**：
  TLS 握手在调用方的栈上跑，页面处理器的栈（6144）不够，会栈溢出。
  网页请求走队列投递给同步任务，等结果返回；同步任务栈 8192。
- **响应队列的所有权归同步任务**：`submit()` 入队成功后就把队列交出去了，
  只有同步任务回完结果才 `vQueueDelete`。两边都删是二次释放，会把堆元数据搞坏，
  表现是 `tlsf_free: block already marked as free` 断言 → 整片复位（实际踩过）。
  处理器等结果超时返回时也不要删，队列由同步任务收尾。
- **外网不通时不发请求**：`bemfa_timer_set_online_check()` 注入的判断函数
  由 `main` 提供（当前借巴法云 MQTT 的连接状态）。连接中途失败会踩 lwIP 的
  select 信号量坑（esp-idf issue #242 / #14957），表现为
  `LoadProhibited in xTaskRemoveFromEventList` 崩溃。
- **`esp_http_client_open()` 第二个参数就是 Content-Length**：传 0 的话 body
  一个字节都发不出去，服务器收到空请求报 `{"code":-1,"msg":"参数错误"}`。
  之后还必须自己 `esp_http_client_write()` 一次。
- **必须走 HTTPS**：请求里带私钥，明文过网不安全。证书包已由
  `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE` 打开。
- **私钥不落组件**：由 `main` 通过 `bemfa_timer_set_credentials()` 注入，
  组件内只存一份副本，不读 `bemfa_key.h`。

## 依赖

`esp_http_client` / `mbedtls`（证书包）/ `cjson` / `scheduler` / `freertos`。

`cjson` 在 ESP-IDF v6 已从核心组件移出，通过 `main/idf_component.yml` 的
`espressif/cjson` 拉取。

## 相关文件

| 文件 | 内容 |
|------|------|
| `bemfa_timer.c` | 云端定时表读写、同步任务、请求队列 |
| `include/bemfa_timer.h` | 对外接口 |
