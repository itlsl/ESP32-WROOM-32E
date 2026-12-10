/**
 * @file llm.c
 * @brief MiniMax 文本模型客户端实现。
 *
 * 走 MiniMax 国内站的 **OpenAI 兼容接口**（端点与模型名可用 NVS 覆盖，Kconfig 是默认值）：
 *   POST https://api.minimax.cn/v1/chat/completions
 *   Authorization: Bearer <API Key>
 *
 * 为什么不用 /v1/text/chatcompletion_v2：那是 MiniMax 的原生接口，**不认 OpenAI 风格的
 * tools 字段**，带工具调用时直接被服务端拒掉（错误码 2013「模型名或参数不合法」）。
 * 要用工具调用（控制硬件、建任务）就必须走 /v1/chat/completions。
 *
 * 流式返回是 SSE：每行 "data: {json}"，其中 choices[0].delta.content 是增量文本，
 * 以 "data: [DONE]" 收尾。解析在 llm_sse.c。
 */
#include "llm.h"

#include "llm_sse.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "mbedtls/x509_crt.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "llm";

/* 信任锚：叶证书的**直接签发者**（DNSPod DV TLS RSA CA 2025）。
 *
 * 为什么不用 IDF 的证书包（esp_crt_bundle_attach）：
 *   api.minimax.cn 的服务端证书链是**交叉签名**的 —— 链上的
 *   `DigiCert Global Root G2` 那张是被 `DigiCert Global Root CA` 交叉签的，
 *   而证书包里的 G2 是自签副本：公钥相同、签名者不同。
 *   ESP 的证书包走 PSA 验签，交叉签名那一级对不上，表现为
 *   "Certificate matched but signature verification failed"，握手直接失败
 *   （PC 上 openssl 验同一条链是通的，说明链本身没问题）。
 *
 * 只钉直接签发者这一张：mbedTLS 验到**信任锚**就收尾，不会再往根上追，
 * 所以链上那张交叉签名的 G2 用不上（钉它只是白占一份 PSA 公钥和内存）。
 *
 * 代价：MiniMax 换了这张中间 CA 就得更新本文件（有效期到 2035 年，轮换概率低）。
 *
 * 现在支持 6 家厂家，每家钉**一张**叶证书的直接签发者（见 load_ca_for_endpoint）：
 *   MiniMax（国内站 .cn / 国际站 .io）→ certs/minimax_ca.pem      DNSPod DV TLS RSA CA 2025
 *   DeepSeek                          → certs/deepseek_ca.pem     TrustAsia DV TLS RSA CA 2025
 *   智谱 GLM（open.bigmodel.cn）      → certs/wotrus_dv_ca.pem    WoTrus RSA DV SSL CA 2
 *   Kimi（api.moonshot.cn）           → certs/digicert_rapidssl_ca.pem  RapidSSL TLS RSA CA G1
 *   豆包（火山方舟 ark.*.volces.com） → certs/digicert_rapidssl_ca.pem  同上（同一张，省一份堆）
 *   千问（dashscope.aliyuncs.com）    → certs/globalsign_gcc_r46_ca.pem GlobalSign GCC R46 OV TLS CA 2025
 */
extern const char minimax_ca_pem_start[] asm("_binary_minimax_ca_pem_start");
extern const char minimax_ca_pem_end[] asm("_binary_minimax_ca_pem_end");
extern const char deepseek_ca_pem_start[] asm("_binary_deepseek_ca_pem_start");
extern const char deepseek_ca_pem_end[] asm("_binary_deepseek_ca_pem_end");
extern const char wotrus_ca_pem_start[] asm("_binary_wotrus_dv_ca_pem_start");
extern const char wotrus_ca_pem_end[] asm("_binary_wotrus_dv_ca_pem_end");
extern const char rapidssl_ca_pem_start[] asm("_binary_digicert_rapidssl_ca_pem_start");
extern const char rapidssl_ca_pem_end[] asm("_binary_digicert_rapidssl_ca_pem_end");
extern const char globalsign_ca_pem_start[] asm("_binary_globalsign_gcc_r46_ca_pem_start");
extern const char globalsign_ca_pem_end[] asm("_binary_globalsign_gcc_r46_ca_pem_end");

/* esp_http_client 用 strlen() 取长度，所以 PEM 必须自己补 NUL 结尾
 * （EMBED_FILES 嵌进来的数据不带结尾的 NUL）。
 *
 * 大小按实际字节定：最大的一张是 wotrus（2191 字节），2304 够用。
 * 这块是静态内存，每省 1 字节都是给堆腾的 —— 握手时要一整块连续内存
 * 做 RSA-4096 验签（见 ca_selfcheck 的说明），静态区越大堆越碎。 */
static char s_ca_pem[2304];

/* 端点的主机名不在信任锚清单里（用户填了「自定义」地址）时回落用 IDF 的证书包。
   证书包在 flash 里（CONFIG_MBEDTLS_CERTIFICATE_BUNDLE 已开），不占 RAM，
   只是握手时要解析的证书多几张、慢一点 —— 换来的是「任意厂商都能连」。 */
static bool s_use_bundle;

#define NVS_NAMESPACE "mzt_llm"
#define NVS_KEY_API_KEY "api_key"
#define NVS_KEY_ENDPOINT "endpoint"
#define NVS_KEY_MODEL "model"
#define NVS_KEY_VENDOR "vendor"

/** 端点、模型名、厂商标识的最大长度。 */
#define ENDPOINT_MAX 128
#define MODEL_MAX 64
#define VENDOR_MAX 16

/** Kconfig 兜底：万一编译期的配置是空的（老固件遗留过空模型名），至少有默认值。 */
#define LLM_DEFAULT_URL "https://api.minimax.cn/v1/chat/completions"

/** 老版本存进 NVS 的端点：MiniMax 原生接口，不认 OpenAI 风格的 tools 字段。 */
#define LLM_LEGACY_URL "https://api.minimax.cn/v1/text/chatcompletion_v2"
#define LLM_DEFAULT_MODEL "MiniMax-M3.1-Flash"

/** 一次从 socket 搬多少字节。 */
#define READ_CHUNK 1024

/**
 * @brief 请求体缓冲：直接在堆上按需分配，不再占用 16KB 静态内存。
 *
 * 原来这块是 16KB 的静态数组（固定上限 + 转拷贝）。现在改成堆上分配：
 * 静态区每一字节都是从堆里抠出来的，而 TLS 握手要一整块**连续**内存
 * 做 RSA-4096 验签（服务端中间 CA 是 4096 位，C5 的硬件加速只到 3072 位，
 * 要落回软件模幂），静态区越大堆就越碎，握手就越容易申请不到。
 *
 * 请求体大小本来就随对话变化（system 提示 + 工具定义 + 历史 + 工具结果），
 * 堆上按需分配正好：多少要多少，没有固定上限，也不会浪费。
 * 上限是 LLM_BODY_MAX（见 llm_body.h），组装时超了就直接报错。
 */

/** 读错误响应体时的上限。 */
#define ERR_BODY_MAX 256

/* ---------------------------------------------------------------- 工具 */

static void set_err(char *buf, size_t len, const char *msg)
{
    if (buf == NULL || len == 0) {
        return;
    }
    snprintf(buf, len, "%s", msg);
}

/**
 * @brief 把 MiniMax 的错误翻成人话。
 *
 * 只翻译**实测确认过**的状态码（1008 / 2013），其余的保持服务端原文 + 码值，
 * 不去猜那些没验证过的码是什么意思。
 */
static void describe_error(long code, const char *raw, char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return;
    }
    const char *hint = NULL;
    switch (code) {
    case 1004:
        hint = "API Key 无效（检查是不是复制全了、是不是这个账号的）";
        break;
    case 1008:
        hint = "MiniMax 账户余额不足，请在 platform.minimax.cn 充值";
        break;
    case 2013:
        hint = "模型名或参数不合法（检查「设置」里的模型名）";
        break;
    default:
        break;
    }
    if (hint != NULL) {
        snprintf(out, out_len, "%s（%ld）", hint, code);
    } else if (raw != NULL && raw[0] != '\0') {
        snprintf(out, out_len, "模型服务返回 %ld：%s", code, raw);
    } else if (code != 0) {
        snprintf(out, out_len, "模型服务返回错误码 %ld", code);
    } else {
        snprintf(out, out_len, "模型服务没有返回内容");
    }
}

/* ---------------------------------------------------------------- 模型健康状态 */

/* 网页上那个圆灯读的就是这个：模型**现在**能不能用。
   ok=true 表示配置齐全且最近一次调用没出错；ok=false 时 reason 是原因。
   只存在内存里，重启后按「配没配 Key」重新判定。 */
static bool s_health_ok;
static char s_health_reason[96];

/** 没配 Key 时的原因文案。 */
#define HEALTH_NO_KEY "还没配置 API Key"

/** 记一次健康状态。reason 传 NULL 或空串表示没问题。 */
static void health_set(bool ok, const char *reason)
{
    s_health_ok = ok;
    snprintf(s_health_reason, sizeof(s_health_reason), "%s", (reason != NULL) ? reason : "");
}

/**
 * 测试结束后更新状态灯。
 *
 * same_as_stored 为 false 时什么都不做 —— 测的是一套还没保存的配置，
 * 跟设备现在用的不是一回事，不该影响灯。
 * err_msg 非空表示这次测失败了。
 */
static void health_after_test(bool same_as_stored, const char *err_msg)
{
    if (!same_as_stored) {
        return;
    }
    if (err_msg == NULL || err_msg[0] == '\0') {
        health_set(true, NULL);
    } else {
        health_set(false, err_msg);
    }
}

void llm_health_get(bool *ok, char *reason, size_t len)
{
    if (ok != NULL) {
        *ok = s_health_ok;
    }
    if (reason != NULL && len > 0) {
        snprintf(reason, len, "%s", s_health_reason);
    }
}

/* ---------------------------------------------------------------- Key 存取 */

bool llm_has_key(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, NVS_KEY_API_KEY, NULL, &len);
    nvs_close(h);
    return err == ESP_OK && len > 1;
}

esp_err_t llm_get_key(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READONLY, &h), TAG, "打开 NVS 失败");
    size_t sz = len;
    esp_err_t err = nvs_get_str(h, NVS_KEY_API_KEY, out, &sz);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    return err;
}

esp_err_t llm_set_key(const char *key)
{
    if (key == NULL || key[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "打开 NVS 失败");
    esp_err_t err = nvs_set_str(h, NVS_KEY_API_KEY, key);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "API Key 已保存到 NVS");
        /* 配置齐了，状态灯先转绿 —— 真能不能用由下一次调用来验证 */
        health_set(true, NULL);
    }
    return err;
}

esp_err_t llm_clear_key(void)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "打开 NVS 失败");
    esp_err_t err = nvs_erase_key(h, NVS_KEY_API_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        /* Key 都没了，肯定用不了 */
        health_set(false, HEALTH_NO_KEY);
    }
    return err;
}

/* ---------------------------------------------------------------- 端点与模型 */

/** 是不是一个像样的配置值：非空、全部可打印 ASCII。 */
static bool is_plain_value(const char *s)
{
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < 0x20 || *p > 0x7E) {
            return false;
        }
    }
    return true;
}

/** 从 NVS 读一个字符串；没存过返回 ESP_ERR_NOT_FOUND。 */
static esp_err_t nvs_get_str_opt(const char *key, char *out, size_t len)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READONLY, &h), TAG, "打开 NVS 失败");
    size_t sz = len;
    esp_err_t err = nvs_get_str(h, key, out, &sz);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    return err;
}

/** 往 NVS 写一个字符串。touch=false 表示「这次不动它」；传空串表示删掉（回到默认值）。 */
static esp_err_t nvs_set_str_opt(const char *key, const char *value, bool touch)
{
    if (!touch) {
        return ESP_OK;
    }
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "打开 NVS 失败");
    esp_err_t err;
    if (!is_plain_value(value)) {
        /* 空串或者带控制字符（脏数据）都当「清掉这一项」，回落到默认值 */
        err = nvs_erase_key(h, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    } else {
        err = nvs_set_str(h, key, value);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t llm_set_endpoint(const char *url, const char *model)
{
    /* 传 NULL = 这一项不动；传空串 = 删掉，回到默认值。 */
    esp_err_t err = nvs_set_str_opt(NVS_KEY_ENDPOINT, url, url != NULL);
    if (err != ESP_OK) {
        return err;
    }
    return nvs_set_str_opt(NVS_KEY_MODEL, model, model != NULL);
}

esp_err_t llm_set_vendor(const char *vendor)
{
    /* 厂商标识只用来让网页的下拉框记住选的是哪家，真值是端点与模型名。 */
    return nvs_set_str_opt(NVS_KEY_VENDOR, vendor, vendor != NULL);
}

esp_err_t llm_get_vendor(char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (nvs_get_str_opt(NVS_KEY_VENDOR, out, len) == ESP_OK && is_plain_value(out)) {
        out[len - 1] = '\0';
        return ESP_OK;
    }
    out[0] = '\0';
    return ESP_ERR_NOT_FOUND;
}

esp_err_t llm_factory_reset(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(h);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    /* Key 没了，状态灯跟着变红 */
    health_set(false, HEALTH_NO_KEY);
    return err;
}

esp_err_t llm_get_endpoint(char *url, size_t url_len, char *model, size_t model_len)
{
    if (url != NULL && url_len > 0) {
        /* NVS 里存的值要是空的或者带控制字符（老版本 bug 留下的脏数据），
           就当成「没存」，回落到默认值。 */
        if (nvs_get_str_opt(NVS_KEY_ENDPOINT, url, url_len) == ESP_OK &&
            is_plain_value(url)) {
            url[url_len - 1] = '\0';
            /* NVS 里存的是老端点就自动换成 OpenAI 兼容端点 ——
               原生接口带工具调用会被服务端拒（2013），用户自己看不出是哪里的问题。 */
            if (strcmp(url, LLM_LEGACY_URL) == 0) {
                snprintf(url, url_len, "%s",
                         CONFIG_MZT_LLM_URL[0] != '\0' ? CONFIG_MZT_LLM_URL : LLM_DEFAULT_URL);
                nvs_set_str_opt(NVS_KEY_ENDPOINT, url, true);
                ESP_LOGW(TAG, "端点已升级为 OpenAI 兼容接口：%s", url);
            }
        } else {
            snprintf(url, url_len, "%s",
                     CONFIG_MZT_LLM_URL[0] != '\0' ? CONFIG_MZT_LLM_URL : LLM_DEFAULT_URL);
        }
    }
    if (model != NULL && model_len > 0) {
        if (nvs_get_str_opt(NVS_KEY_MODEL, model, model_len) == ESP_OK &&
            is_plain_value(model)) {
            model[model_len - 1] = '\0';
        } else {
            snprintf(model, model_len, "%s",
                     CONFIG_MZT_LLM_MODEL[0] != '\0' ? CONFIG_MZT_LLM_MODEL : LLM_DEFAULT_MODEL);
        }
    }
    return ESP_OK;
}

/**
 * 按端点挑对应的信任锚，装进 s_ca_pem。
 *
 * **每个端点只装一张**：mbedTLS 会把证书里的公钥导入 **PSA 密钥库**，
 * 而那个密钥库是动态扩容、不释放的 —— 多钉一张信任锚，就多一份
 * PSA 公钥常驻堆里。而堆一紧，`mbedtls_ssl_setup()` 要的 12KB
 * **连续**内存就分配不出来，握手直接失败（页面显示「连不上模型服务」，
 * 其实网络好好的）。所以按端点选，别一股脑全塞进去。
 *
 * 认的是**主机名**，不是厂商名 —— 用户在网页上可以自己填端点，
 * 只有域名对得上才换锚；认不出来（用户填了清单外的「自定义」地址）
 * 就回落用 IDF 的证书包，不钉死任何一张。
 */
static esp_err_t load_ca_for_endpoint(const char *url)
{
    const char *start = NULL;
    const char *end = NULL;
    if (url != NULL) {
        if (strstr(url, "minimax") != NULL) {
            start = minimax_ca_pem_start;
            end = minimax_ca_pem_end;
        } else if (strstr(url, "deepseek") != NULL) {
            start = deepseek_ca_pem_start;
            end = deepseek_ca_pem_end;
        } else if (strstr(url, "bigmodel.cn") != NULL) {
            /* 智谱 GLM */
            start = wotrus_ca_pem_start;
            end = wotrus_ca_pem_end;
        } else if (strstr(url, "moonshot.cn") != NULL || strstr(url, "volces.com") != NULL) {
            /* Kimi 与豆包（火山方舟）用的是同一张 RapidSSL 中间 CA */
            start = rapidssl_ca_pem_start;
            end = rapidssl_ca_pem_end;
        } else if (strstr(url, "aliyuncs.com") != NULL) {
            /* 千问 DashScope */
            start = globalsign_ca_pem_start;
            end = globalsign_ca_pem_end;
        }
    }

    if (start == NULL) {
        s_use_bundle = true;
        ESP_LOGI(TAG, "端点不在信任锚清单里，改用 IDF 证书包校验");
        return ESP_OK;
    }

    size_t len = (size_t)(end - start);
    if (len == 0 || len >= sizeof(s_ca_pem)) {
        ESP_LOGE(TAG, "信任锚证书长度异常：%u 字节", (unsigned)len);
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(s_ca_pem, start, len);
    s_ca_pem[len] = '\0';
    s_use_bundle = false;
    return ESP_OK;
}

/**
 * @brief 启动时把钉的信任锚解析一遍（自检）。
 *
 * 顺带有个副作用很重要：mbedTLS 把证书里的公钥导入 **PSA 密钥库**，
 * 而 PSA 的易失密钥槽是**第一次导入时一整块连续内存**（十几个槽 × 槽结构体大小）。
 * 这块内存在进程内**只分配一次**（只有进程退出时才整体释放），
 * 所以「第一次导入发生在什么时候」很关键：开机时堆还空，申请得到；
 * 等到握手时堆已经被 TLS 收/发缓冲切碎，就申请不到了 —— 报 `-141`
 * （PSA 内存不足），签名校验随之失败，握手报 `-0x2700`（证书验不过）。
 * 所以开机就把锚解析一遍，让 PSA 那块内存提前落位。
 *
 * mbedTLS 4.x 的 PEM 解析要求长度**含末尾的 '\0'**。
 */
static void ca_selfcheck(void)
{
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    ESP_LOGI(TAG, "解析信任锚前：堆 %u，最大连续块 %u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(0));
    int ret = mbedtls_x509_crt_parse(&crt, (const unsigned char *)s_ca_pem, strlen(s_ca_pem) + 1);
    ESP_LOGI(TAG, "解析信任锚后：堆 %u，最大连续块 %u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(0));
    if (ret == 0) {
        ESP_LOGI(TAG, "信任锚 %u 字节（PEM），解析正常", (unsigned)strlen(s_ca_pem));
    } else {
        ESP_LOGE(TAG, "信任锚 %u 字节（PEM），解析失败：%d", (unsigned)strlen(s_ca_pem), ret);
    }
    mbedtls_x509_crt_free(&crt);
}

esp_err_t llm_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "NVS 初始化返回 %s（多半是别的组件已经初始化过）", esp_err_to_name(err));
    }
    /* 堆余量要盯住：TLS 握手要连续几 KB 的内存（见 README 的踩坑记录） */
    ESP_LOGI(TAG, "剩余堆 %u 字节", (unsigned)esp_get_free_heap_size());
    char url[ENDPOINT_MAX];
    char model[MODEL_MAX];
    llm_get_endpoint(url, sizeof(url), model, sizeof(model));
    /* 装一次当前端点的信任锚，顺带自检它能不能解析。
       回落证书包时没有锚可解析（s_ca_pem 是空的），跳过自检。 */
    if (load_ca_for_endpoint(url) == ESP_OK && !s_use_bundle) {
        ca_selfcheck();
    }

    ESP_LOGI(TAG, "模型客户端就绪：%s / %s", url, model);
    /* 状态灯的初始状态：配了 Key 先算可用，没配就是红的 */
    bool has_key = llm_has_key();
    health_set(has_key, has_key ? NULL : HEALTH_NO_KEY);
    return ESP_OK;
}

/* ---------------------------------------------------------------- 工具定义 */

/** 上次验过的工具清单（用于跳过重复验证）。 */
static const llm_tool_def_t *s_checked_tools;
static size_t s_checked_count;

/**
 * @brief 验一遍工具的 schema 合不合法。
 *
 * schema 是手写的 JSON —— 有一张不合法，整个请求都会被服务端拒，
 * 而错误信息只说「index N 处语法错」，很难看出是哪张 schema。
 * 一张一张验（每次只占一张 schema 的内存），有一张不合法就把工具整体丢掉 ——
 * 至少还能正常聊天。
 *
 * 请求体本身是手拼的（见 llm_body.c）：拼完不用 cJSON 再解一遍，
 * 那会把堆切碎、又变成当初「请求体组装失败」的老毛病。
 *
 * 验过的结果**缓存**：工具定义是编译期常量，每轮请求都重新解析一遍
 * 等于每 250ms 在堆上建 7 棵 cJSON 树再拆掉 —— 白白把堆切碎。
 */
static bool tools_schemas_valid(const llm_tool_def_t *tools, size_t count)
{
    if (tools == NULL || count == 0) {
        return true;
    }
    /* 同一份工具定义（同一地址、同一张 schema 串）验过一次就不必再验 */
    if (tools == s_checked_tools && count == s_checked_count) {
        return true;
    }
    for (size_t i = 0; i < count; i++) {
        if (tools[i].name == NULL || tools[i].name[0] == '\0' ||
            tools[i].parameters == NULL || tools[i].parameters[0] == '\0') {
            ESP_LOGE(TAG, "第 %u 个工具的名字或 schema 是空的", (unsigned)i);
            return false;
        }
        cJSON *schema = cJSON_Parse(tools[i].parameters);
        if (schema == NULL || !cJSON_IsObject(schema)) {
            cJSON_Delete(schema);
            ESP_LOGE(TAG, "工具 %s 的 schema 不是合法的 JSON 对象", tools[i].name);
            return false;
        }
        cJSON_Delete(schema);
    }
    s_checked_tools = tools;
    s_checked_count = count;
    return true;
}

/* ---------------------------------------------------------------- 连接复用 */

/**
 * @brief 常驻连接：跨提问、跨轮次复用同一条 HTTPS 连接。
 *
 * 为什么要复用：每次请求都重新 TLS 握手要 **1.1~1.6 秒**（实测），
 * 而整轮问答才 3 秒上下 —— 握手占掉一半。连接留着接着用，这段时间直接省掉。
 *
 * 复用条件（全满足才复用）：
 *   - 端点没变（换了端点就是另一台服务器，另一条连接）；
 *   - 空闲没超过 CONN_IDLE_MAX_MS（服务端一般 60 秒就把空闲连接关了）；
 *   - 上一次的响应体读干净了（chunked 的结尾不读掉，下次会串数据）；
 *   - 服务端说了 keep-alive（回了 Connection: close 就不复用）。
 *
 * 复用失败（服务端已经把连接关了）→ 丢掉重连，重试一次。
 *
 * ⚠️ 只有会话任务会碰这条连接 —— agent.c 里问答和连通性测试都跑在同一个
 * FreeRTOS 任务（chat_task）上，所以这里不需要加锁。
 */
#define CONN_IDLE_MAX_MS 60000

/** 收尾时读残留响应体最多等这么久（等太久不如直接重连）。 */
#define DRAIN_TIMEOUT_MS 300

/** 常驻的 HTTP 客户端（NULL = 现在没有）。 */
static esp_http_client_handle_t s_conn;

/** s_conn 连的是哪个端点。 */
static char s_conn_url[ENDPOINT_MAX];

/** s_conn 本轮请求用的超时（收尾读残留时要还原回去）。 */
static int s_conn_timeout_ms;

/** s_conn 上次用完的时刻（毫秒）。 */
static int64_t s_conn_idle_ms;

/** 把常驻连接彻底丢掉（下次重新握手）。 */
static void conn_drop(void)
{
    if (s_conn != NULL) {
        esp_http_client_close(s_conn);
        esp_http_client_cleanup(s_conn);
        s_conn = NULL;
    }
    s_conn_url[0] = '\0';
    s_conn_timeout_ms = 0;
    s_conn_idle_ms = 0;
}

/**
 * @brief 拿一条能用的连接（必要时新建）。
 *
 * @return NULL = 客户端起不来（堆不够）
 */
static esp_http_client_handle_t conn_take(const char *url)
{
    int64_t now = esp_timer_get_time() / 1000;
    bool rebuild = (s_conn == NULL);
    if (!rebuild) {
        rebuild = (strcmp(s_conn_url, url) != 0) ||
                  (now - s_conn_idle_ms > CONN_IDLE_MAX_MS);
    }
    if (rebuild) {
        conn_drop();
        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = CONFIG_MZT_LLM_TIMEOUT_MS,
            /* 校验服务端证书，不做「跳过校验」那种自欺欺人的配置。
               清单内的厂商钉一张中间 CA（省堆，见文件头注释）；
               清单外的自定义端点回落 IDF 证书包（flash 里，不占 RAM）。
               PEM 直接给 .cert_pem 即可：IDF 的 set_cert_data 会把长度 +1
               （含末尾 '\0'），正好符合 mbedTLS 4.x 判定 PEM 格式的要求。 */
            .cert_pem = s_use_bundle ? NULL : s_ca_pem,
            .crt_bundle_attach = s_use_bundle ? esp_crt_bundle_attach : NULL,
            .buffer_size = READ_CHUNK * 2,
            /* 发送缓冲要装得下整个请求体 —— 请求体装不下时服务端会等一个残缺的
               body，表现为「模型服务没回话」（网络和服务器都好好的，是本地的锅）。
               三个任务工具加进来后请求体到 3.4KB 上下，4KB 够用。
               缓冲每大 1KB 都是堆 —— 堆一碎，握手就拿不到 12KB 连续块。 */
            .buffer_size_tx = 2048,
            /* 让 TCP 层开着 keepalive：服务端把连接关了，本地能早点发现，
               不至于等到下一次请求才发现连接是死的。 */
            .keep_alive_enable = true,
            .disable_auto_redirect = true,
        };
        s_conn = esp_http_client_init(&cfg);
        if (s_conn == NULL) {
            return NULL;
        }
        snprintf(s_conn_url, sizeof(s_conn_url), "%s", url);
        ESP_LOGI(TAG, "新建连接");
    } else {
        ESP_LOGI(TAG, "复用已有连接");
    }
    return s_conn;
}

/**
 * @brief 把响应体剩下的部分读完，让这条连接能接着用。
 *
 * SSE 是 chunked 的：读到 `data: [DONE]` 时，结尾的 `0\r\n\r\n` 往往还在路上。
 * 不读干净的话，下次复用这条连接时这几个字节会被当成下一个响应的头 → 串数据，
 * 表现为「模型突然回了一段乱码」。
 *
 * @return true = 读干净了（可以复用）；false = 没读干净（只能丢弃重连）
 */
static bool drain_response(esp_http_client_handle_t client)
{
    if (esp_http_client_is_complete_data_received(client)) {
        return true;
    }
    /* 收尾最多等 DRAIN_TIMEOUT_MS：正常情况几十毫秒就收完了。
       等太久还不如直接重连（这条连接多半是废了）。 */
    esp_http_client_set_timeout_ms(client, DRAIN_TIMEOUT_MS);
    char discard[256];
    int64_t deadline = esp_timer_get_time() / 1000 + DRAIN_TIMEOUT_MS;
    while (!esp_http_client_is_complete_data_received(client)) {
        if (esp_timer_get_time() / 1000 > deadline) {
            break;
        }
        int r = esp_http_client_read(client, discard, sizeof(discard));
        if (r <= 0) {
            break;
        }
    }
    bool done = esp_http_client_is_complete_data_received(client);
    esp_http_client_set_timeout_ms(client, s_conn_timeout_ms);
    return done;
}

/* ---------------------------------------------------------------- 对话 */

/** 一次流式响应的总时限（毫秒）。 */
#define STREAM_MAX_MS 25000

/**
 * 调试：把收到的工具分片原文打出来。
 *
 * MiniMax 的流式格式和 OpenAI 的不完全一样 —— 看不清原文就没法正确解析。
 * 用 LOGD：默认日志级别是 INFO，这行平时不刷屏，排查时再打开。
 */
static void on_tool_raw(const char *raw, void *ctx)
{
    (void)ctx;
    ESP_LOGD(TAG, "工具分片原文：%s", raw);
}

/**
 * @brief 发一次请求并流式收结果。
 *
 * key / url / model 由调用方指定 —— 「用设备里存的」和「用临时的值试一下」
 * 走的是同一条路径。
 */
static esp_err_t chat_stream_with(const char *key, const char *url, const char *model,
                                   const llm_message_t *messages, size_t count,
                                   const llm_tool_def_t *tools, size_t tool_count,
                                   const llm_tool_result_t *results, size_t result_count,
                                   llm_delta_cb_t on_delta, void *ctx,
                                   llm_tool_cb_t on_tool, void *tool_ctx,
                                   char *err_msg, size_t err_len,
                                   int max_tokens, int timeout_ms)
{
    if (err_msg != NULL && err_len > 0) {
        err_msg[0] = '\0';
    }
    if (messages == NULL || count == 0) {
        set_err(err_msg, err_len, "没有可发送的消息");
        return ESP_ERR_INVALID_ARG;
    }
    if (key == NULL || key[0] == '\0') {
        set_err(err_msg, err_len, "还没配置 API Key，去「设置 → 模型配置」里填一个");
        return ESP_ERR_INVALID_STATE;
    }
    /* ★ 设备时间没校准 → 服务器证书会被判定为「尚未生效」→ 握手必败。
       提前说清楚，别报「连不上模型服务」那种把人带偏的错。 */
    time_t now = time(NULL);
    if (now < 1735689600) { /* 2025-01-01 之前 = 明显没校过时 */
        set_err(err_msg, err_len, "设备时间没校准（还没联网对过时），服务器证书验不过");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "设备时间 %lld", (long long)now);

    /* 信任锚按端点选：每个端点一张，多带一张就多占一份堆（见 load_ca_for_endpoint） */
    if (load_ca_for_endpoint(url) != ESP_OK) {
        set_err(err_msg, err_len, "信任锚证书装不下");
        return ESP_FAIL;
    }

    /* 工具的 schema 有一张不合法就把工具整体丢掉（至少还能正常聊天）。 */
    size_t use_tool_count = tool_count;
    if (use_tool_count > 0 && !tools_schemas_valid(tools, tool_count)) {
        ESP_LOGE(TAG, "工具定义有问题，本次不带工具");
        use_tool_count = 0;
    }

    /* 请求体是手拼的（llm_body.c）：一次分配、一次成型。
       不用 cJSON 建树是因为建树会把堆切碎、打印时还要申请 16KB 连续块 ——
       请求体一越过 8KB 就必然失败（见 llm_body.c 开头）。 */
    size_t body_len = 0;
    const char *body_err = NULL;
    char *body = llm_body_build(model, max_tokens, messages, count,
                                 use_tool_count > 0 ? tools : NULL, use_tool_count,
                                 results, result_count, &body_len, &body_err);
    if (body == NULL) {
        set_err(err_msg, err_len, body_err != NULL ? body_err : "请求体组装失败");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "请求体 %u 字节", (unsigned)body_len);
    /* 堆碎片诊断：TLS 握手要**连续**的一大块（mbedTLS 上下文约 9KB +
       PSA 密钥导入），总量够但切碎了照样分配不出来。
       「连不上模型服务」十有八九是这里。 */
    ESP_LOGI(TAG, "堆 %u 字节，最大连续块 %u 字节",
             (unsigned)heap_caps_get_free_size(0),
             (unsigned)heap_caps_get_largest_free_block(0));
    /* body 就留在堆上，握手完再释放：静态区省下 16KB，
       换回来的连续内存比请求体本身占的那点大得多。 */

    /* 连接：能复用就复用（同端点、空闲不太久、上一条读干净了）。
       复用能省掉一次 TLS 握手 —— 实测 1.1~1.6 秒，占整轮问答的一半。 */
    esp_http_client_handle_t client = conn_take(url);
    if (client == NULL) {
        set_err(err_msg, err_len, "HTTP 客户端起不来");
        free(body);
        return ESP_FAIL;
    }
    /* 超时按本次请求来（连通性测试要短超时，问答要长超时） */
    esp_http_client_set_timeout_ms(client, timeout_ms);
    s_conn_timeout_ms = timeout_ms;

    char auth[192];
    snprintf(auth, sizeof(auth), "Bearer %s", key);

    esp_err_t ret = ESP_FAIL;
    llm_sse_t parser;
    bool reusable = false;

    /* 发请求 + 收响应头。
     *
     * 复用的连接可能已经被服务端关掉了（空闲超时）—— 这种情况换条新的重试一次。
     * 只在这一段重试：一旦开始读流，重试会把已经吐给用户的字重复一遍。
     */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt > 0) {
            ESP_LOGW(TAG, "连接用不了，换一条新的重试");
            conn_drop();
            client = conn_take(url);
            if (client == NULL) {
                set_err(err_msg, err_len, "HTTP 客户端起不来");
                break;
            }
            esp_http_client_set_timeout_ms(client, timeout_ms);
        }
        esp_http_client_set_header(client, "Authorization", auth);
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_header(client, "Accept", "text/event-stream");

        /* open 的 write_len 就是请求体长度：它会带出正确的 Content-Length 头。
           请求体要自己 write 出去 —— fetch_headers 只读响应头，不会替我们发体。 */
        int64_t t_open = esp_timer_get_time();
        if (esp_http_client_open(client, (int)body_len) != ESP_OK) {
            set_err(err_msg, err_len, "连不上模型服务（刚连上网时域名可能还没生效，稍等几秒再试）");
            continue;
        }
        /* 打点：连接 + TLS 握手花了多久（回答慢的时候，握手是大头还是模型是大头，
           一看这个数就知道；复用连接时这个数几乎是 0） */
        ESP_LOGI(TAG, "连接+TLS握手 %lld ms", (long long)((esp_timer_get_time() - t_open) / 1000));
        if (esp_http_client_write(client, body, (int)body_len) != (int)body_len) {
            set_err(err_msg, err_len, "请求体没发完");
            continue;
        }
        int64_t t_head = esp_timer_get_time();
        if (esp_http_client_fetch_headers(client) < 0) {
            set_err(err_msg, err_len, "模型服务没回话");
            continue;
        }
        ESP_LOGI(TAG, "等模型首个响应头 %lld ms", (long long)((esp_timer_get_time() - t_head) / 1000));
        ret = ESP_OK;
        break;
    }
    if (ret != ESP_OK) {
        goto out;
    }

    llm_sse_init_tools(&parser, on_delta, ctx, on_tool, tool_ctx);
    llm_sse_set_tool_raw_cb(&parser, on_tool_raw, NULL);

    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        char eb[ERR_BODY_MAX];
        int n = 0;
        int r;
        while (n < (int)sizeof(eb) - 1 &&
               (r = esp_http_client_read(client, eb + n, sizeof(eb) - 1 - n)) > 0) {
            n += r;
        }
        eb[n] = '\0';
        ESP_LOGE(TAG, "模型服务返回 %d：%s", status, eb);

        char human[ERR_BODY_MAX];
        llm_sse_extract_error(eb, human, sizeof(human));
        char msg[ERR_BODY_MAX + 64];
        describe_error(llm_sse_error_code(eb), human, msg, sizeof(msg));
        set_err(err_msg, err_len, msg);
        ret = ESP_FAIL;
        goto out;
    }

    /* 流式读：收到一段就吐一段 */
    char buf[READ_CHUNK];
    int r;
    int64_t deadline = esp_timer_get_time() / 1000 + STREAM_MAX_MS;
    while ((r = esp_http_client_read(client, buf, sizeof(buf))) > 0) {
        llm_sse_feed(&parser, buf, (size_t)r);
        if (parser.done) {
            break;
        }
        /* 总时限：模型有时会陷入「同一个工具反复生成」的循环，流永远不结束。
           没有这个上限，socket 超时之前一个工具也执行不了。 */
        if (esp_timer_get_time() / 1000 > deadline) {
            ESP_LOGW(TAG, "流式响应超过 %d 毫秒还没结束，强行收尾", STREAM_MAX_MS);
            break;
        }
    }
    /* 收尾：服务端不一定给结尾换行（错误体就是一段裸 JSON） */
    llm_sse_finish(&parser);

    if (r < 0) {
        set_err(err_msg, err_len, "读回复时断开了");
        ret = ESP_FAIL;
    } else if (parser.err[0] != '\0') {
        /* 200 的响应里也可能带错误（余额不足之类），照样要告诉用户 */
        char msg[ERR_BODY_MAX + 64];
        describe_error(parser.status_code, parser.err, msg, sizeof(msg));
        set_err(err_msg, err_len, msg);
        ret = ESP_FAIL;
    } else if (!parser.got_delta && parser.tool_count == 0) {
        /* 一个字都没收到：这是「静默失败」，必须报错，
           否则页面上只会显示一个空气泡，用户以为是模型没话说。
           （模型只回工具调用、不回正文时 tool_count > 0，不算失败。） */
        set_err(err_msg, err_len, "模型服务没有返回任何内容");
        ret = ESP_FAIL;
    }

out:
    /* 这次能不能把连接留下来给下一次用：
       响应体读干净了 + 服务端说了 keep-alive + 这一轮没出错。 */
    if (ret == ESP_OK) {
        reusable = drain_response(client) && esp_http_client_is_persistent_connection(client);
        if (!reusable) {
            ESP_LOGI(TAG, "这条连接下次不能用了，下次重新握手");
        }
    }
    if (reusable) {
        /* 连接留着：下次直接接着用，省一次 TLS 握手（1.1~1.6 秒） */
        s_conn_idle_ms = esp_timer_get_time() / 1000;
    } else {
        conn_drop();
    }
    free(body);
    /* 每次请求都要 9KB 连续堆做 TLS 握手 —— 连着几次请求会把堆搞碎。
       打印出来才看得见是哪一轮开始不够的。 */
    ESP_LOGI(TAG, "本次请求结束，剩余堆 %u 字节，最大连续块 %u 字节",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(0));
    return ret;
}

esp_err_t llm_chat_stream(const llm_message_t *messages, size_t count,
                          llm_delta_cb_t on_delta, void *ctx,
                          char *err_msg, size_t err_len)
{
    /* 不带工具、不带工具结果 —— 就是一个普通的问答 */
    return llm_chat_stream_tools(messages, count, NULL, 0, NULL, 0,
                                  on_delta, ctx, NULL, NULL, err_msg, err_len);
}

esp_err_t llm_chat_stream_tools(const llm_message_t *messages, size_t count,
                                 const llm_tool_def_t *tools, size_t tool_count,
                                 const llm_tool_result_t *results, size_t result_count,
                                 llm_delta_cb_t on_delta, void *ctx,
                                 llm_tool_cb_t on_tool, void *tool_ctx,
                                 char *err_msg, size_t err_len)
{
    char key[160];
    if (llm_get_key(key, sizeof(key)) != ESP_OK) {
        set_err(err_msg, err_len, "还没配置 API Key，去「设置 → 模型配置」里填一个");
        health_set(false, HEALTH_NO_KEY);
        return ESP_ERR_INVALID_STATE;
    }
    char url[ENDPOINT_MAX];
    char model[MODEL_MAX];
    llm_get_endpoint(url, sizeof(url), model, sizeof(model));

    esp_err_t ret = chat_stream_with(key, url, model, messages, count,
                                     tools, tool_count, results, result_count,
                                     on_delta, ctx, on_tool, tool_ctx,
                                     err_msg, err_len, 2048, CONFIG_MZT_LLM_TIMEOUT_MS);
    /* 状态灯跟着最近一次调用走：这次通了就绿，这次报错就红并记下原因 */
    if (ret == ESP_OK) {
        health_set(true, NULL);
    } else {
        health_set(false, (err_msg != NULL && err_msg[0] != '\0') ? err_msg : "模型调用失败");
    }
    return ret;
}

/* ---------------------------------------------------------------- 连通性测试 */

/** 测试请求的上限：只要模型能回一句话就够了，别让它写长文。 */
#define TEST_MAX_TOKENS 32

/** 测试的超时：比正常问答短，别让 httpd 卡太久。 */
#define TEST_TIMEOUT_MS 10000

/** 测试用的提问。 */
static const char *TEST_PROMPT = "只回复两个字：正常";

/** 收集增量正文的回调。 */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} collect_ctx_t;

static void on_collect(const char *text, size_t len, void *ctx)
{
    collect_ctx_t *c = (collect_ctx_t *)ctx;
    if (c == NULL || text == NULL) {
        return;
    }
    size_t room = c->cap - 1 - c->len;
    size_t n = (len < room) ? len : room;
    memcpy(c->buf + c->len, text, n);
    c->len += n;
    c->buf[c->len] = '\0';
}

esp_err_t llm_test(const char *key, const char *url, const char *model,
                   char *reply, size_t reply_len, char *err_msg, size_t err_len)
{
    if (err_msg != NULL && err_len > 0) {
        err_msg[0] = '\0';
    }
    if (reply != NULL && reply_len > 0) {
        reply[0] = '\0';
    }

    /* 没指定的就用设备里存的 —— 「不保存先试一下」和「测已存的」都走这里 */
    char key_buf[160];
    if (key == NULL || key[0] == '\0') {
        if (llm_get_key(key_buf, sizeof(key_buf)) != ESP_OK) {
            set_err(err_msg, err_len, "还没配置 API Key");
            health_set(false, HEALTH_NO_KEY);
            return ESP_ERR_INVALID_STATE;
        }
        key = key_buf;
    }

    char url_buf[ENDPOINT_MAX];
    char model_buf[MODEL_MAX];
    llm_get_endpoint(url_buf, sizeof(url_buf), model_buf, sizeof(model_buf));

    /* 记下「测的是不是设备里存的那套」——
       只有是的时候才该动状态灯：拿一把还没保存的新 Key 来试，
       不该把已保存配置的灯带红。 */
    bool same_as_stored = (key == key_buf);
    if (!same_as_stored) {
        char stored[160];
        same_as_stored = (llm_get_key(stored, sizeof(stored)) == ESP_OK) &&
                         (strcmp(stored, key) == 0);
    }
    same_as_stored = same_as_stored &&
                     (url == NULL || url[0] == '\0' || strcmp(url, url_buf) == 0) &&
                     (model == NULL || model[0] == '\0' || strcmp(model, model_buf) == 0);

    if (url == NULL || url[0] == '\0') {
        url = url_buf;
    }
    if (model == NULL || model[0] == '\0') {
        model = model_buf;
    }

    llm_message_t msg = { "user", TEST_PROMPT };
    char buf[256] = "";
    collect_ctx_t c = { buf, 0, sizeof(buf) };

    esp_err_t err = chat_stream_with(key, url, model, &msg, 1,
                                      NULL, 0, NULL, 0,
                                      on_collect, &c, NULL, NULL,
                                      err_msg, err_len, TEST_MAX_TOKENS, TEST_TIMEOUT_MS);
    if (err != ESP_OK) {
        health_after_test(same_as_stored, err_msg);
        return err;
    }
    if (buf[0] == '\0') {
        set_err(err_msg, err_len, "模型连上了，但没回话");
        health_after_test(same_as_stored, err_msg);
        return ESP_FAIL;
    }
    if (reply != NULL && reply_len > 0) {
        snprintf(reply, reply_len, "%s", buf);
    }
    health_after_test(same_as_stored, NULL);
    return ESP_OK;
}
