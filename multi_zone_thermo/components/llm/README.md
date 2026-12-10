# llm —— 模型协议层

## 职责

只管「怎么跟模型说话」：拼请求体、发 HTTPS、逐段解析 SSE 流、把模型要调用的工具交给上层。

**不懂业务**：不知道什么是温室、什么是继电器、什么是任务。问什么、拿到工具调用后干什么，
都是上层（`agent`）的事。这样这一层可以脱离硬件单独测试。

接口统一走 **OpenAI 兼容的 `POST <endpoint>/chat/completions`**，所以换模型厂商不用改固件。

## 对外接口

| 函数 | 作用 |
|---|---|
| `llm_init()` | 本地准备：读 NVS、装信任锚并自检。不联网 |
| `llm_has_key()` / `llm_get_key()` / `llm_set_key()` / `llm_clear_key()` | API Key 的读写 |
| `llm_set_endpoint(url, model)` / `llm_get_endpoint(url, model)` | 端点与模型名。**传 NULL = 这一项不动；传空串 = 回到 Kconfig 默认值** |
| `llm_set_vendor(v)` / `llm_get_vendor(out, len)` | 厂商标识，只为网页下拉框记住选的是哪家 |
| `llm_health_get(ok, reason, len)` | 状态灯读它：「现在能不能问模型」 |
| `llm_chat_stream(...)` | 一次流式对话，收到一段回调一段 |
| `llm_chat_stream_tools(...)` | 带工具的流式对话。`on_tool` 拿到的参数是**模型原始输出，不可信**，调用方必须自己校验 |
| `llm_test(key, url, model, reply, err)` | 连通性测试。传 NULL/空串 = 用设备里存的；传了值就**不落盘**先试 |
| `llm_factory_reset()` | 清掉整个 `mzt_llm` 命名空间（Key、端点、模型名、厂商） |

`llm_chat_stream*` 与 `llm_test` 都是**阻塞**调用，必须放在自己的任务里跑，
**不能放在 httpd handler 里**（会把 Web 服务卡住，栈也不够）。

## 依赖

`esp_http_client`、`esp-tls`、`mbedtls`、`cjson`、`nvs_flash`、`esp_timer`、`freertos`。

不依赖任何业务组件。依赖方向：`web_server → agent → llm`。

## 存储

NVS 命名空间 `mzt_llm`：

| 键 | 内容 |
|---|---|
| `api_key` | API Key（页面只回显末四位） |
| `endpoint` | 完整 URL |
| `model` | 模型名 |
| `vendor` | 厂商标识 |

读回来的值要过 `is_plain_value()`（非空 + 全可打印 ASCII），不合法就当「没存」回落默认值。

## TLS 信任锚

清单内的厂商**各钉一张中间 CA**（`certs/*.pem`，`EMBED_FILES` 进 flash），
按端点的主机名挑一张装进 `s_ca_pem`：

| 主机名含 | 证书 |
|---|---|
| `minimax` | `minimax_ca.pem`（DNSPod DV TLS RSA CA 2025） |
| `deepseek` | `deepseek_ca.pem`（TrustAsia DV TLS RSA CA 2025） |
| `bigmodel.cn` | `wotrus_dv_ca.pem`（WoTrus RSA DV SSL CA 2） |
| `moonshot.cn` / `volces.com` | `digicert_rapidssl_ca.pem`（RapidSSL TLS RSA CA G1） |
| `aliyuncs.com` | `globalsign_gcc_r46_ca.pem`（GlobalSign GCC R46 OV TLS CA 2025） |
| 其它（自定义端点） | **回落 IDF 证书包**（`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE` 已开，在 flash 里不占 RAM） |

### 踩过的坑

- **每个端点只装一张**。mbedTLS 会把证书公钥导入 PSA 密钥库，那个库动态扩容**不释放** ——
  多钉一张就多一份常驻堆。堆一紧，`mbedtls_ssl_setup()` 要的连续内存就分配不出来，
  握手失败，页面显示「连不上模型服务」而网络其实好好的。
- **开机就把锚解析一遍**（`ca_selfcheck()`）。PSA 的易失密钥槽是第一次导入时一整块连续内存，
  进程内只分配一次；开机时堆还空申请得到，等握手时堆已经被切碎就申请不到了。
- **不用证书包验 MiniMax**：它的证书链是交叉签名的，证书包里的 G2 是自签副本，
  走 PSA 验签对不上，表现为「Certificate matched but signature verification failed」。
  钉直接签发者就收尾，不会往根上追。
- **中间 CA 会轮换**。钉死的那张到期后全线连不上 —— 重跑 `certs/fetch_certs.sh` 更新 PEM 重新烧。
  自定义端点走证书包，不受这个影响。

## 其它踩过的坑

- **请求体手拼，不用 cJSON 建树**（`llm_body.c`）。建树会把堆切碎，打印时还要申请一大块连续内存，
  请求体一超过 8KB 就必然失败。做法是先算精确长度 → 一次 `malloc` → 按同一套公式写。
  上限 `LLM_BODY_MAX = 12288`（本项目从 16384 砍下来的，堆紧）。
- **`choices` 是数组**，必须 `cJSON_GetArrayItem(choices, 0)`。
- **错误体不一定带 `data:` 前缀**，裸 JSON 也要解；**HTTP 200 不代表成功**，要看 `base_resp.status_code`。
- **响应不一定以换行结尾**，读完必须调 `llm_sse_finish()` 处理半行。
- **工具参数分片有两种形态**（OpenAI 真增量 / MiniMax 三段式），判据是「拼起来是不是合法 JSON」。
- **多个可选字段必须各自独立解析**。写成 `if (取a || 取b)` 会把 b 短路掉，
  存进 NVS 的就是一个空值。
- **时间没校准 → 证书判「尚未生效」→ 握手必败**。`chat_stream_with()` 里提前判
  `time() < 1735689600` 并报人话，别让它显示成「连不上模型服务」。
- **刚联网的 1~3 秒内 DNS 还没生效**，表现为 `esp_http_client_open()` 秒败（实测 86~178ms）。
  错误文案写的是「刚连上网时域名可能还没生效，稍等几秒再试」。
- **`llm_test` 吃约 11KB 栈**（实测栈高水位剩余 3348 字 / 14336）。测试任务栈不能低于 14336。

## 主机单元测试

```bash
components/llm/test/run_host_test.sh
```

`llm_body.c` 与 `llm_sse.c` 是纯逻辑，不碰硬件也不碰网络，可以在主机上直接跑。
