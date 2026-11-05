/*
 * aliyun_mqtt —— 阿里云物联网平台 MQTT 接入实现
 *
 * 连接生命周期由主循环通过 aliyun_mqtt_ensure_connected() 驱动，而不是交给
 * 客户端自带的自动重连 —— 因为签名带时间戳，重连时必须重新签名，
 * 而 espressif/mqtt 1.1.0 没有运行期改凭据的接口，只能销毁重建。
 * 顺带避免了「在 MQTT 事件回调里销毁客户端」造成的死锁。
 */

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "psa/crypto.h"

#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mqtt_client.h"   /* espressif/mqtt 组件的头（该组件把 esp_mqtt_client.h 改名了） */

#include "aliyun_mqtt.h"

#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

#define TAG "aliyun_mqtt"

#define NVS_NAMESPACE        "mzt_aliyun"
#define NVS_KEY_PK           "pk"
#define NVS_KEY_DN           "dn"
#define NVS_KEY_DS           "ds"

#define MQTT_BUFFER_SIZE     2048
#define ALINK_PAYLOAD_MAX    4096   /* 上行报文体上限：23 个属性 + 8 条定时表 */
/* 两次建连尝试之间的最小间隔。
   注意 esp_timer_get_time() 返回的是微秒，这里按微秒写：5 秒 = 5_000_000 us。 */
#define RETRY_INTERVAL_US    (5 * 1000 * 1000)

static esp_mqtt_client_handle_t s_client;
static bool  s_connected;
static bool  s_configured;
static int64_t s_last_attempt_us;
static int   s_msg_id;

static char s_host[128];
static char s_product_key[ALIYUN_PK_MAX + 1];
static char s_device_name[ALIYUN_DN_MAX + 1];
static char s_device_secret[ALIYUN_DS_MAX + 1];
static char s_topic_post[160];   /* /sys/<pk>/<dn>/thing/event/property/post */
static char s_topic_sub[160];    /* /sys/<pk>/<dn>/thing/# */

static uint16_t s_port = 1883;
static int      s_securemode = 3;
static bool     s_use_tls;

static aliyun_cmd_handler_t s_cmd_handler;
static void *s_cmd_ctx;

/* 下行报文暂存：MQTT_DATA 可能分多段送达 */
static char s_rx_buf[MQTT_BUFFER_SIZE];
static int  s_rx_len;

/* -------------------------------------------------------------------------
 * 签名
 * ---------------------------------------------------------------------- */

/**
 * 取当前 Unix 毫秒时间戳。
 *
 * 必须在 SNTP 对时之后调用，否则时间戳停在 1970 年，阿里云会判定设备时间异常。
 */
static int64_t now_epoch_ms(void)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0) {
        return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    }
    return (int64_t)time(NULL) * 1000;
}

/**
 * 拼签名原文。
 *
 * 阿里云的规则：把参与签名的参数按参数名的字母序排好，依次把「参数名+参数值」
 * 拼起来。参与签名的参数固定是 clientId、deviceName、productKey、timestamp 四个，
 * 顺序就是字母序，改了就签不过。
 *
 * 这里签名用的 clientId 是 "<productKey>.<deviceName>"（不带 securemode 扩展段）。
 */
static esp_err_t build_sign_content(char *out, size_t out_len,
                                     const char *product_key,
                                     const char *device_name,
                                     int64_t timestamp_ms)
{
    int n = snprintf(out, out_len,
                     "clientId%s.%sdeviceName%sproductKey%stimestamp%lld",
                     product_key, device_name,
                     device_name,
                     product_key,
                     (long long)timestamp_ms);
    if (n < 0 || n >= (int)out_len) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

/**
 * HMAC-SHA256。
 *
 * mbedTLS 4.x 取消了用 MD 接口算 HMAC 的做法（md_setup 的 hmac 参数必须填 0），
 * 官方只留 PSA 一条路：把密钥作为易失型密钥导入 PSA，算完立刻销毁。
 * PSA 子系统由 IDF 在启动时自动初始化，这里不用管。
 */
static esp_err_t hmac_sha256(const uint8_t *key, size_t key_len,
                             const uint8_t *data, size_t data_len,
                             uint8_t out[32])
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&attr, (uint16_t)(key_len * 8));
    psa_set_key_lifetime(&attr, PSA_KEY_LIFETIME_VOLATILE);

    mbedtls_svc_key_id_t key_id = 0;
    psa_status_t st = psa_import_key(&attr, key, key_len, &key_id);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "PSA 导入密钥失败: %d", (int)st);
        return ESP_FAIL;
    }

    size_t mac_len = 0;
    st = psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                         data, data_len, out, 32, &mac_len);
    psa_destroy_key(key_id);

    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "PSA HMAC 计算失败: %d", (int)st);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/**
 * 计算 password：HMAC-SHA256(deviceSecret, 签名原文) 的小写 hex。
 */
esp_err_t aliyun_sign_password(char *out_hex, size_t out_len,
                                const char *product_key,
                                const char *device_name,
                                const char *device_secret,
                                int64_t timestamp_ms)
{
    if (out_hex == NULL || product_key == NULL || device_name == NULL ||
        device_secret == NULL || out_len < 65) {
        return ESP_ERR_INVALID_ARG;
    }

    char content[256];
    esp_err_t err = build_sign_content(content, sizeof(content),
                                       product_key, device_name, timestamp_ms);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t mac[32];
    err = hmac_sha256((const uint8_t *)device_secret, strlen(device_secret),
                      (const uint8_t *)content, strlen(content), mac);
    if (err != ESP_OK) {
        return err;
    }

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2]     = hex[mac[i] >> 4];
        out_hex[i * 2 + 1] = hex[mac[i] & 0x0f];
    }
    out_hex[64] = '\0';
    return ESP_OK;
}

/**
 * 拼 clientId。
 *
 * 末尾的竖线不能少，少了 broker 会拒（CONNACK 4）。
 */
esp_err_t aliyun_build_client_id(char *out, size_t out_len,
                                  const char *product_key,
                                  const char *device_name,
                                  int securemode,
                                  int64_t timestamp_ms)
{
    if (out == NULL || product_key == NULL || device_name == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    int n = snprintf(out, out_len,
                     "%s.%s|securemode=%d,signmethod=hmacsha256,timestamp=%lld|",
                     product_key, device_name,
                     securemode,
                     (long long)timestamp_ms);
    if (n < 0 || n >= (int)out_len) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * 凭据存取（NVS）
 * ---------------------------------------------------------------------- */

bool aliyun_credentials_valid(const aliyun_credentials_t *c)
{
    return c != NULL &&
           c->product_key[0] != '\0' &&
           c->device_name[0] != '\0' &&
           c->device_secret[0] != '\0';
}

/**
 * 从 NVS 读一个字符串型键。
 */
static esp_err_t nvs_read_str(nvs_handle_t h, const char *key, char *out, size_t out_len)
{
    size_t len = out_len;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    if (err != ESP_OK) {
        out[0] = '\0';
        return err;
    }
    return ESP_OK;
}

/**
 * 往 NVS 写一个字符串型键。
 */
static esp_err_t nvs_write_str(nvs_handle_t h, const char *key, const char *value)
{
    return nvs_set_str(h, key, value);
}

esp_err_t aliyun_credentials_load(aliyun_credentials_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    nvs_read_str(h, NVS_KEY_PK, out->product_key, sizeof(out->product_key));
    nvs_read_str(h, NVS_KEY_DN, out->device_name, sizeof(out->device_name));
    nvs_read_str(h, NVS_KEY_DS, out->device_secret, sizeof(out->device_secret));
    nvs_close(h);

    if (!aliyun_credentials_valid(out)) {
        memset(out, 0, sizeof(*out));
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t aliyun_credentials_save(const aliyun_credentials_t *in)
{
    if (in == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    err  = nvs_write_str(h, NVS_KEY_PK, in->product_key);
    if (err == ESP_OK) err = nvs_write_str(h, NVS_KEY_DN, in->device_name);
    if (err == ESP_OK) err = nvs_write_str(h, NVS_KEY_DS, in->device_secret);
    if (err == ESP_OK) err = nvs_commit(h);

    nvs_close(h);
    return err;
}


/**
 * 阿里云 IoT 平台的中间 CA 证书（CN=Aliyun）。
 *
 * 阿里云的 broker 用的是**私有根证书**「Aliyun IoT Root CA」，
 * 不在 Mozilla 公共根证书库里 —— 走默认证书包校验会直接报
 * "No matching trusted root certificate found"。
 *
 * 这里把 broker 握手时发下来的这张中间 CA 当信任锚：
 * 它签发了 broker 的叶子证书，链能验通。
 * 比「整个公共根证书库都信」更严 —— 只信这一张。
 *
 * 换证书的取法：
 *   openssl s_client -connect <broker>:8883 -showcerts </dev/null
 * 证书到期时间是 2043 年；阿里云若更换中间证书，需要同步更新这里。
 */
static const char ALIYUN_IOT_CA_PEM[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIID2TCCAsGgAwIBAgISChIzkI92qYteQlquA8bKhGmRMA0GCSqGSIb3DQEBCwUA\n"
    "MHcxCzAJBgNVBAYTAkNOMREwDwYDVQQIDAhaaGVqaWFuZzERMA8GA1UEBwwISGFu\n"
    "Z3pob3UxEzARBgNVBAoMCkFsaXl1biBJb1QxEDAOBgNVBAsMB1Jvb3QgQ0ExGzAZ\n"
    "BgNVBAMMEkFsaXl1biBJb1QgUm9vdCBDQTAeFw0yMzA3MDQwNzMzMDZaFw00MzA3\n"
    "MDQwNzMzMDZaMHAxCzAJBgNVBAYTAkNOMREwDwYDVQQIDAhaaGVqaWFuZzERMA8G\n"
    "A1UEBwwISGFuZ3pob3UxEzARBgNVBAoMCkFsaXl1biBJb1QxFTATBgNVBAsMDElv\n"
    "VCBQbGF0Zm9ybTEPMA0GA1UEAwwGQWxpeXVuMIIBIjANBgkqhkiG9w0BAQEFAAOC\n"
    "AQ8AMIIBCgKCAQEAnBzNOcedgkEYiZey6paqMygQ69XznKkVqtfXjLdcjhLAJ+Wf\n"
    "jlfE22zBemod6mfhlX6IBz80adb5LhIYobTyKLriYjKkv79FNSXNVCRRSKoMERf1\n"
    "E34o/AWi1O2wIA8XHTL8QJI+BMeyz5drua+BeF8xRF4URh2yFNobEaZ0A70rru45\n"
    "R8I4jVUmitpPVMDciDGG7v3PKIAIAOa0E1bTHfrUNaAtMKsvXvnemmnP2QvdGoiu\n"
    "DJ1ExuwTHJ46pgBQSNIzYL2ycLeVq+8xrNnjkwE5WCa1Y8pvYa5n/uuAyAEk5hGx\n"
    "dRmvr4PuwcCXl0vPD8JOcltjJkHgdjaPG8dY0wIDAQABo2YwZDASBgNVHRMBAf8E\n"
    "CDAGAQH/AgEAMA4GA1UdDwEB/wQEAwIBBjAdBgNVHQ4EFgQUiqN6snXikulZLpEg\n"
    "iS5XOjNiLxswHwYDVR0jBBgwFoAUkWHoKi2hDlS1/rYpcT/Ue+aKhP8wDQYJKoZI\n"
    "hvcNAQELBQADggEBAJWd59EmrJsNK2iRnc0kd+4wXluHh632eMYp3/sFRACfu4+I\n"
    "X7IcoQVwI0hZ8bzDwG7RpbFW6P6yNxmCq9J7EsCy2q3/DiAr+v/hGW+35p/29pHK\n"
    "PgvimO1iuIvYWB9YYa8WvL5L8USChUHtrE3g7+HmHjmDKX+vh7oOpUYTQLwEX4Gs\n"
    "hFiqgPxrSlLNziVaMMUvy7YPp45mDumvURLm+LWPsvRMrk5QLCbqs/AKhj6Hh+oj\n"
    "xgixI4hC+w/qLEjYhMXIlQcoqjfJi2tzg43RayikVs2MvqWKWqaHuflDg7ASwatK\n"
    "dNNWM+9UdIXoypP9XYdeNrBpMdZ54mjLgcizUsE=\n"
    "-----END CERTIFICATE-----";

/**
 * 把阿里云 IoT 的 CA 挂到 TLS 配置上。
 *
 * 默认证书包只认 Mozilla 公共根证书，而阿里云 IoT 用的是私有根证书，
 * 直接挂默认包会报 "No matching trusted root certificate found"。
 * 这里在默认包之外额外挂上阿里云自己的中间 CA —— 只多信这一张，
 * 不比默认包更宽松。
 *
 * @param conf mbedtls_ssl_config 指针（由 esp-tls 传入）
 * @return 成功返回 ESP_OK
 */
static esp_err_t aliyun_tls_attach(void *conf)
{
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    /* 先挂默认证书包：公共根证书照常能校验 */
    esp_err_t ret = esp_crt_bundle_attach(conf);
    if (ret != ESP_OK) {
        return ret;
    }
#endif

    /* CA 只解析一次，之后每次重连复用。
       mbedtls_ssl_conf_ca_chain() 只存指针不接管所有权，
       所以这个结构必须活到 ssl 配置销毁为止 —— 用静态变量最稳。 */
    static mbedtls_x509_crt aliyun_ca;
    static bool aliyun_ca_ready = false;

    if (!aliyun_ca_ready) {
        mbedtls_x509_crt_init(&aliyun_ca);
        if (mbedtls_x509_crt_parse(&aliyun_ca,
                                  (const unsigned char *)ALIYUN_IOT_CA_PEM,
                                  strlen(ALIYUN_IOT_CA_PEM) + 1) != 0) {
            mbedtls_x509_crt_free(&aliyun_ca);
            ESP_LOGE(TAG, "阿里云 CA 证书解析失败");
            return ESP_FAIL;
        }
        aliyun_ca_ready = true;
    }

    mbedtls_ssl_conf_ca_chain((mbedtls_ssl_config *)conf, &aliyun_ca, NULL);
    ESP_LOGI(TAG, "已挂载阿里云 IoT CA 证书");
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * MQTT 连接管理
 * ---------------------------------------------------------------------- */

void aliyun_mqtt_set_command_handler(aliyun_cmd_handler_t handler, void *ctx)
{
    s_cmd_handler = handler;
    s_cmd_ctx = ctx;
}

/**
 * MQTT 事件回调：处理连接状态变化与下行报文。
 *
 * 报文可能被分成多个 MQTT_DATA 事件送达，按 current_data_offset 拼接，
 * 收齐 total_data_len 才算一条完整报文。
 */
static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch (id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "已连接阿里云 %s", s_host);
        /* 订阅整个 thing 命名空间：阿里云不同版本文档里的下行 topic 路径不一致
           （有的写 thing/property/post，有的写 thing/service/property/set），
           通配订阅一次兜住全部，靠报文里的 method 字段区分处理。 */
        esp_mqtt_client_subscribe(s_client, s_topic_sub, 1);
        ESP_LOGI(TAG, "已订阅 %s", s_topic_sub);
        break;

    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "与阿里云断开");
        break;

    case MQTT_EVENT_DATA:
        if (event->current_data_offset == 0) {
            s_rx_len = 0;
        }
        if (event->data_len > 0 &&
            s_rx_len + event->data_len < (int)sizeof(s_rx_buf)) {
            memcpy(s_rx_buf + s_rx_len, event->data, event->data_len);
            s_rx_len += event->data_len;
            s_rx_buf[s_rx_len] = '\0';
        }
        /* s_rx_len 在上面已经把本段累加进去了，这里不能再加 data_len，
           否则重复计数：单包送达的报文永远凑不到 total_data_len，
           下行设置就一次都进不去。 */
        if (s_rx_len == (int)event->total_data_len) {
            ESP_LOGI(TAG, "收到云端报文 len=%d: %s", s_rx_len, s_rx_buf);
            if (s_cmd_handler) {
                s_cmd_handler(s_rx_buf, s_rx_len, s_cmd_ctx);
            }
        }
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT 错误");
        s_connected = false;
        break;

    default:
        break;
    }
}

/**
 * 销毁当前客户端。
 */
static void destroy_client(void)
{
    if (s_client != NULL) {
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    s_connected = false;
}

/**
 * 建立连接：按当前时间戳重新签名，创建客户端并启动。
 *
 * 三元组每次建连都从 NVS 重读 —— 那是唯一真源，设置页改完立即生效。
 */
static esp_err_t create_client(void)
{
    aliyun_credentials_t cred;
    esp_err_t err = aliyun_credentials_load(&cred);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "未配置阿里云三元组，暂不连接");
        return ESP_ERR_NOT_FOUND;
    }
    snprintf(s_product_key, sizeof(s_product_key), "%s", cred.product_key);
    snprintf(s_device_name, sizeof(s_device_name), "%s", cred.device_name);
    snprintf(s_device_secret, sizeof(s_device_secret), "%s", cred.device_secret);

    snprintf(s_topic_post, sizeof(s_topic_post), "/sys/%s/%s/thing/event/property/post",
             s_product_key, s_device_name);
    snprintf(s_topic_sub, sizeof(s_topic_sub), "/sys/%s/%s/thing/#",
             s_product_key, s_device_name);

    int64_t ts = now_epoch_ms();

    char client_id[160];
    char password[80];
    err = aliyun_build_client_id(client_id, sizeof(client_id),
                                 s_product_key, s_device_name,
                                 s_securemode, ts);
    if (err != ESP_OK) {
        return err;
    }
    err = aliyun_sign_password(password, sizeof(password),
                               s_product_key, s_device_name, s_device_secret, ts);
    if (err != ESP_OK) {
        return err;
    }

    char username[ALIYUN_DN_MAX + ALIYUN_PK_MAX + 2];
    snprintf(username, sizeof(username), "%s&%s", s_device_name, s_product_key);

    char uri[160];
    snprintf(uri, sizeof(uri), "%s://%s:%u",
             s_use_tls ? "mqtts" : "mqtt", s_host, s_port);

    ESP_LOGI(TAG, "连接阿里云 %s，设备 %s/%s", uri, s_product_key, s_device_name);

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = uri,
        .credentials.client_id = client_id,
        .credentials.username = username,
        .credentials.authentication.password = password,
        .session.keepalive = 120,
        .network.timeout_ms = 10000,
        .network.disable_auto_reconnect = true,   /* 重连由主循环驱动，见文件头 */
        .buffer.size = MQTT_BUFFER_SIZE,
        .buffer.out_size = MQTT_BUFFER_SIZE,
    };

    if (s_use_tls) {
        mqtt_cfg.broker.verification.crt_bundle_attach = aliyun_tls_attach;
    }

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "mqtt 客户端创建失败");
        return ESP_FAIL;
    }

    esp_mqtt_client_register_event(s_client, MQTT_EVENT_CONNECTED, mqtt_event_handler, NULL);
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_DISCONNECTED, mqtt_event_handler, NULL);
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_DATA, mqtt_event_handler, NULL);
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_ERROR, mqtt_event_handler, NULL);

    err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt 启动失败: %s", esp_err_to_name(err));
        destroy_client();
        return err;
    }

    s_last_attempt_us = esp_timer_get_time();
    return ESP_OK;
}

esp_err_t aliyun_mqtt_start(const aliyun_mqtt_config_t *cfg)
{
    if (cfg == NULL || cfg->host == NULL || cfg->host[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    snprintf(s_host, sizeof(s_host), "%s", cfg->host);
    s_port = cfg->port ? cfg->port : 1883;
    s_securemode = cfg->securemode ? cfg->securemode : 3;
    s_use_tls = cfg->use_tls;

    s_configured = true;
    s_last_attempt_us = 0;   /* 首次允许立即建连 */
    aliyun_mqtt_ensure_connected();
    return ESP_OK;
}

void aliyun_mqtt_stop(void)
{
    destroy_client();
    s_configured = false;
}

void aliyun_mqtt_reconnect(void)
{
    destroy_client();
    s_last_attempt_us = 0;   /* 允许下一次 ensure_connected() 立即重建 */
}

void aliyun_mqtt_ensure_connected(void)
{
    if (!s_configured) {
        return;
    }

    int64_t now = esp_timer_get_time();
    if (now - s_last_attempt_us < RETRY_INTERVAL_US) {
        return;
    }

    /* 不管建连成不成功都更新时间戳：失败也要等下个间隔才重试，
       否则没三元组时每秒打一条「未配置」把日志刷爆。 */
    s_last_attempt_us = now;

    if (s_client == NULL) {
        create_client();
        return;
    }

    if (!s_connected) {
        /* 断开了：重建客户端重新签名（时间戳变了，旧签名不再适用） */
        ESP_LOGI(TAG, "重建连接");
        destroy_client();
        create_client();
    }
}

bool aliyun_mqtt_is_connected(void)
{
    return s_connected;
}

esp_err_t aliyun_mqtt_publish_property(const char *params_json, int len)
{
    char id[16];
    snprintf(id, sizeof(id), "%d", ++s_msg_id);
    return aliyun_mqtt_reply_property(id, params_json, len);
}

esp_err_t aliyun_mqtt_reply_property(const char *msg_id, const char *params_json, int len)
{
    if (!s_connected || s_client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (params_json == NULL || len <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *id = (msg_id && msg_id[0]) ? msg_id : "0";

    /* 报文体可能接近 1KB，放栈上会撑爆 main_task 的 3.5KB 栈。
       改 static 移出栈；同时 publish 可能被主循环和 MQTT 事件回调并发调用，
       用锁保护这段（static payload 是临界资源）。 */
    static char payload[ALINK_PAYLOAD_MAX];
    static SemaphoreHandle_t s_pub_lock;
    if (s_pub_lock == NULL) {
        s_pub_lock = xSemaphoreCreateMutex();
        if (s_pub_lock == NULL) {
            ESP_LOGE(TAG, "创建 publish 锁失败");
            return ESP_FAIL;
        }
    }

    xSemaphoreTake(s_pub_lock, portMAX_DELAY);
    int n = snprintf(payload, sizeof(payload),
                     "{\"id\":\"%s\",\"version\":\"1.0\","
                     "\"method\":\"thing.property.post\",\"params\":{%s}}",
                     id, params_json);
    if (n < 0 || n >= (int)sizeof(payload)) {
        ESP_LOGE(TAG, "上报报文过长（%d 字节）", n);
        xSemaphoreGive(s_pub_lock);
        return ESP_ERR_INVALID_SIZE;
    }

    int ret = esp_mqtt_client_publish(s_client, s_topic_post, payload, n, 0, 0);
    xSemaphoreGive(s_pub_lock);

    if (ret < 0) {
        ESP_LOGE(TAG, "属性上报失败: %d", ret);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "已上报 %d 字节到 %s", n, s_topic_post);
    return ESP_OK;
}
