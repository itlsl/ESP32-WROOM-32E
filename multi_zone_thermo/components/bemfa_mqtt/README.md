# bemfa_mqtt —— 巴法云（Bemfa）MQTT 接入

设备的云端通道：上报 6 路温度，接收 APP 下发的开关机 / 模式 / 目标温度。

## 巴法云的三条硬规矩

违反任何一条都表现为「连上了但没数据」：

1. **ClientID 必须是控制台里的私钥**，不是主题名。巴法云靠私钥识别设备，
   用主题名会被 broker 拒（CONNACK 5 not authorised）。
2. **上报必须用 QoS 0**。broker 对 QoS 1 的 PUBLISH **从不回 PUBACK**，
   客户端会把它当未确认消息反复重发，30 秒后过期丢弃。
3. **必须主动订阅主题**。巴法云靠订阅判定「设备在线」，只 publish 不订阅则 online 恒为 false。

## 数据格式

格式由主题名末三位的设备类型码决定：

| 类型码 | 格式 | 例子 |
|--------|------|------|
| `004` 传感器 | `#温度#湿度#开关#光照#pm2.5#心率`，只传温度就是 `#21` | `#21.5` |
| `010` 温控器 | `t1=25.3,t2=26.1` | — |

**格式不对时云端仍会存下原始字符串，但 APP 显示 0** —— 开头的 `#` 不能省。

## 上行与下行

| 方向 | 主题 | 内容 |
|------|------|------|
| 上行 | `<主题名>/up` | 数据（QoS 0）。用 `/up` 后缀是为了只更新云端数据展示、**不推给订阅者**，杜绝设备自收自发 |
| 下行 | `<主题名>` | APP 发的指令，设备订阅它来收 |

下行报文（010 温控器，实测抓包，与空调 005 同构）：

```
on#模式#温度      开机 + 设模式 + 设目标温度
off               关机
```

模式码：`0` 自动 `2` 制冷 `3` 制热 `4` 通风 `5` 节能。温度是**绝对值**。

## 对外接口

```c
void      bemfa_mqtt_set_command_handler(bemfa_cmd_handler_t handler, void *ctx);
esp_err_t bemfa_mqtt_start(const bemfa_config_t *cfg);   /* 幂等 */
bool      bemfa_mqtt_is_connected(void);
esp_err_t bemfa_mqtt_publish_to(const char *topic, const char *payload);
```

## 依赖

`mqtt`（espressif/mqtt 组件）。

## 关键约束

- **`bemfa_mqtt_start()` 幂等**：WiFi 断线重连后会被再次调用。
  重建客户端会导致旧任务泄漏，且两个相同 ClientID 的连接会互相踢下线；
  直接返回，由客户端自身的重连机制负责恢复。
- **上报时主题要拼 `/up`**：直接发 `<主题名>` 或 `<主题名>/set` 会被推给订阅该主题的设备。
- **本组件不解析 010 报文**：协议解析在 `main` 里（`on_bemfa_command`），
  本组件只负责把报文原样交给回调。
- **组件名不叫 mqtt_client**：是为了避开与 espressif/mqtt 组件的 `mqtt_client.h` 撞名。

## 相关文件

| 文件 | 内容 |
|------|------|
| `bemfa_mqtt.c` | 客户端创建、事件处理、订阅与上报 |
| `include/bemfa_mqtt.h` | 对外接口、`bemfa_config_t`、协议说明 |
