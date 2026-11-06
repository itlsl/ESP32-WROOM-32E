# aliyun_mqtt —— 阿里云物联网平台 MQTT 接入

只做三件事：**签名、连上、收发**。物模型怎么映射不在这里（那是 `aliyun_thing` 的事）。

## 阿里云的规矩

### 1. CONNECT 必须带签名

```
clientId = "<pk>.<dn>|securemode=<2|3>,signmethod=hmacsha256,timestamp=<毫秒>|"
username = "<dn>&<pk>"
password = HMAC-SHA256(deviceSecret, 签名原文) 的小写 hex
```

签名原文按**参数名字母序**拼「参数名 + 参数值」：

```
clientId<pk>.<dn>deviceName<dn>productKey<pk>timestamp<毫秒>
```

首尾的竖线不能少，少了 broker 直接拒（CONNACK 4）。

### 2. timestamp 参与签名 → 签名会过期

每次重连都得重新算签名。`espressif/mqtt` v1.1.0 没有运行期改凭据的接口
（`esp_mqtt_client_set_credentials()` 是 v2 才有的），所以只能销毁重建客户端。

### 3. 必须等 SNTP 对上时间

签名用的是系统时间。ESP32 没 RTC，没校过时 `gettimeofday()` 返回 1970 年，
阿里云会判定设备时间异常直接拒连接。调用方（`main`）要等 `scheduler_time_valid()`
再启动本组件。

### 4. TLS：阿里云用的是私有根证书

连接参数默认走 **TLS 直连**（`MZT_ALIYUN_USE_TLS=1`、`MZT_ALIYUN_PORT=8883`、
`MZT_ALIYUN_SECUREMODE=2`）。`securemode` 写进 clientId 并参与签名，
**必须与实际连接方式一致**，改一个就要改全部三个。

阿里云 IoT 的 broker 用的是**私有根证书**「Aliyun IoT Root CA」，
不在 Mozilla 公共根证书库里 —— 直接挂默认证书包会报
`No matching trusted root certificate found`，握手直接失败。

本组件的解法：自己写挂载函数 `aliyun_tls_attach()`，
在默认证书包之外**额外挂上阿里云自己的中间 CA**（`CN=Aliyun`）当信任锚 ——
broker 的叶子证书就是它签发的，链能验通，而且比默认包更严（只多信这一张）。

证书以 PEM 字符串的形式内嵌在 `aliyun_mqtt.c` 里（`ALIYUN_IOT_CA_PEM`），
有效期到 2043 年。阿里云若更换中间证书，用下面的命令重新取：

```bash
openssl s_client -connect <broker>:8883 -showcerts </dev/null
```

### 5. topic 必须在 `/sys/` 命名空间里

- 上报：`/sys/<pk>/<dn>/thing/event/property/post`
- 订阅：`/sys/<pk>/<dn>/thing/#`

阿里云 broker 不接受命名空间以外的 topic。

## 签名怎么算的（mbedTLS 4.x 的坑）

mbedTLS 4.x **取消了用 MD 接口算 HMAC**：

- `mbedtls_md_setup(ctx, info, hmac)` 的 `hmac` 参数**必须填 0**
- `mbedtls_md_hmac_setup/starts/update/finish` 是私有 API，被
  `#if defined(MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS)` 守卫着

官方只留 PSA 一条路，本组件就走它：

```c
psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
psa_set_key_bits(&attr, key_len * 8);
psa_set_key_lifetime(&attr, PSA_KEY_LIFETIME_VOLATILE);

psa_import_key(&attr, key, key_len, &key_id);
psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_256), data, len, mac, 32, &mac_len);
psa_destroy_key(key_id);
```

PSA 子系统由 IDF 在启动时自动初始化（`mbedtls/port/esp_psa_crypto_init.c`），
不用自己调 `psa_crypto_init()`。密钥是易失型（volatile）的，算完立刻销毁，不占 key slot。

## 连接生命周期

**不用客户端自带的自动重连**，改由主循环驱动：

```
main 循环每 1 秒调 aliyun_mqtt_ensure_connected()
    ├─ 没客户端            → 用新时间戳重新签名，建客户端并启动
    └─ 有客户端但没连上    → 销毁旧的，用新时间戳重新建
```

为什么不用自动重连：自动重连会拿**旧的凭据**去连，而签名带时间戳，过期就废。
自己驱动才能保证每次都是新签名。

也顺带避开了「在 MQTT 事件回调里销毁客户端」的死锁 —— 事件回调跑在 MQTT 自己的任务里，
在里面调 `esp_mqtt_client_destroy()` 会等自己退出。

两次建连尝试之间至少隔 5 秒（`RETRY_INTERVAL_MS`），避免凭据错误时疯狂重试打爆日志。

## 凭据存在哪

NVS，namespace `mzt_aliyun`，三个键：`pk` / `dn` / `ds`。

**三元组是唯一真源，每次建连都重新读**。所以设置页改完保存调用
`aliyun_mqtt_reconnect()` 就能生效，不用重启设备。

固件与仓库里都不含密钥 —— 同一份固件刷到多台设备，各填各的三元组。

## 对外接口

| 函数 | 用途 |
|------|------|
| `aliyun_mqtt_start(cfg)` | 记下连接参数（host/port/TLS/securemode），开始建连 |
| `aliyun_mqtt_ensure_connected()` | 主循环周期调用，维持连接 |
| `aliyun_mqtt_reconnect()` | 设置页改完凭据后调用，立刻重建连接 |
| `aliyun_mqtt_stop()` | 彻底停止（释放客户端，不再自动重连） |
| `aliyun_mqtt_is_connected()` | 是否已连接 |
| `aliyun_mqtt_publish_property(params, len)` | 上报一组属性，自动生成报文 id |
| `aliyun_mqtt_reply_property(id, params, len)` | 用指定 id 上报（回读云端下发时用） |
| `aliyun_mqtt_set_command_handler(cb, ctx)` | 注册下行报文回调 |
| `aliyun_credentials_load/save/valid()` | 三元组的 NVS 读写 |
| `aliyun_sign_password()` | 单独暴露签名函数，主机上可做同算法自检 |

## 依赖

- `mqtt` —— espressif/mqtt 组件（注意它的头文件叫 `mqtt_client.h`，不是 `esp_mqtt_client.h`）
- `mbedtls` —— PSA 签名
- `nvs_flash` —— 凭据存取
- `esp-tls` —— TLS 模式
- `esp_crt_bundle` —— 默认证书包（`mbedtls` 组件的一部分）
