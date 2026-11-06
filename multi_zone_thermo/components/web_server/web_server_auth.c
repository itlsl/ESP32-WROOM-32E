/*
 * web_server_auth —— 网页登录与会话管理实现
 *
 * 详见 web_auth.h 的说明。要点：
 *   - 口令哈希用 PSA 的 SHA-256 算（mbedTLS 4.x 里 mbedtls_sha256() 已被移除）
 *   - 会话表在内存里，httpd 每个连接一个任务，所以用互斥量保护
 */

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "psa/crypto.h"

#include "aliyun_thing.h"
#include "web_auth.h"

#define TAG "web_auth"

#define NVS_NS        "mzt_auth"
#define NVS_KEY_PWD   "pwd"   /* 口令的 SHA-256 十六进制，64 字符 */
#define NVS_KEY_DEF   "def"   /* u8：1 = 仍在用出厂初始口令 */

#define TOKEN_HEX_LEN 32      /* 16 字节随机数 → 32 个十六进制字符 */
#define HASH_HEX_LEN  64      /* SHA-256 → 64 个十六进制字符 */

/** 连续登录失败多少次后临时锁定 */
#define LOGIN_FAIL_LIMIT  5
/** 锁定时长（秒） */
#define LOGIN_LOCK_SEC    30
/** 新口令的最短长度 */
#define PASSWORD_MIN_LEN  4

/** 一个登录会话 */
typedef struct {
    char    token[TOKEN_HEX_LEN + 1];
    int64_t expire_us;
} session_t;

static session_t s_sessions[WEB_AUTH_SESSION_MAX];
static char s_pwd_hash[HASH_HEX_LEN + 1];   /* 当前口令的 SHA-256 十六进制 */
static bool s_pwd_is_default = true;

/** 会话表与登录计数的锁 */
static SemaphoreHandle_t s_lock;

/** 连续失败次数与锁定截止时刻（esp_timer 微秒） */
static int     s_fail_count;
static int64_t s_lock_until_us;

/* ------------------------------------------------------------------ */
/* 内部工具                                                            */
/* ------------------------------------------------------------------ */

/**
 * 算 SHA-256 并转成小写十六进制。
 *
 * @param in  输入串
 * @param out 输出缓冲，至少 65 字节
 */
static void sha256_hex(const char *in, char *out)
{
    uint8_t digest[32];
    size_t len = sizeof(digest);

    psa_status_t st = psa_hash_compute(PSA_ALG_SHA_256,
                                        (const uint8_t *)in, strlen(in),
                                        digest, sizeof(digest), &len);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "SHA-256 计算失败: %d", (int)st);
        out[0] = '\0';
        return;
    }
    for (size_t i = 0; i < len; i++) {
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
    out[len * 2] = '\0';
}

/**
 * 比较两个口令哈希。
 *
 * 逐字节累积差异再判断，避免比较过程中提前返回。
 * 局域网上 timing 攻击不现实，但这个代价几乎为零，没必要留口子。
 */
static bool hash_equal(const char *a, const char *b)
{
    unsigned char diff = 0;

    for (int i = 0; i < HASH_HEX_LEN; i++) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0;
}

/**
 * 生成一个随机会话令牌（32 个十六进制字符）。
 */
static void make_token(char *out)
{
    uint8_t raw[TOKEN_HEX_LEN / 2];

    esp_fill_random(raw, sizeof(raw));
    for (size_t i = 0; i < sizeof(raw); i++) {
        snprintf(out + i * 2, 3, "%02x", raw[i]);
    }
    out[TOKEN_HEX_LEN] = '\0';
}

/**
 * 从请求的 Cookie 头里取出会话令牌。
 *
 * @return true 表示带了一个格式正确的令牌
 */
static bool cookie_token(httpd_req_t *req, char *out, size_t out_size)
{
    char buf[256];

    if (httpd_req_get_hdr_value_str(req, "Cookie", buf, sizeof(buf)) != ESP_OK) {
        return false;
    }

    const char *p = strstr(buf, WEB_AUTH_COOKIE "=");
    if (p == NULL) {
        return false;
    }
    p += strlen(WEB_AUTH_COOKIE) + 1;

    size_t n = strcspn(p, "; ");
    if (n == 0 || n >= out_size) {
        return false;
    }
    memcpy(out, p, n);
    out[n] = '\0';
    return true;
}

/**
 * 找到与请求对应的有效会话下标。
 *
 * 调用方必须已持有 s_lock。
 *
 * @return 下标；没有有效会话时返回 -1
 */
static int session_index(httpd_req_t *req)
{
    char token[TOKEN_HEX_LEN + 1];

    if (!cookie_token(req, token, sizeof(token))) {
        return -1;
    }

    int64_t now = esp_timer_get_time();
    for (int i = 0; i < WEB_AUTH_SESSION_MAX; i++) {
        if (s_sessions[i].token[0] == '\0') {
            continue;
        }
        if (s_sessions[i].expire_us <= now) {
            s_sessions[i].token[0] = '\0';
            continue;
        }
        if (strncmp(s_sessions[i].token, token, TOKEN_HEX_LEN) == 0) {
            return i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

void web_auth_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }

    char default_hash[HASH_HEX_LEN + 1];
    sha256_hex(WEB_AUTH_DEFAULT_PASS, default_hash);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 失败: %s", esp_err_to_name(err));
        memcpy(s_pwd_hash, default_hash, sizeof(s_pwd_hash));
        s_pwd_is_default = true;
        return;
    }

    char stored[HASH_HEX_LEN + 1] = { 0 };
    size_t len = sizeof(stored);
    err = nvs_get_str(h, NVS_KEY_PWD, stored, &len);

    if (err != ESP_OK || len != sizeof(stored)) {
        /* 没有口令记录：写入初始口令的哈希，并打上「仍是初始口令」的标记 */
        nvs_set_str(h, NVS_KEY_PWD, default_hash);
        nvs_set_u8(h, NVS_KEY_DEF, 1);
        nvs_commit(h);
        memcpy(s_pwd_hash, default_hash, sizeof(s_pwd_hash));
        s_pwd_is_default = true;
    } else {
        memcpy(s_pwd_hash, stored, sizeof(s_pwd_hash));
        uint8_t def = 1;
        nvs_get_u8(h, NVS_KEY_DEF, &def);
        s_pwd_is_default = (def != 0);
    }
    nvs_close(h);

    ESP_LOGI(TAG, "管理口令已就绪（%s）",
             s_pwd_is_default ? "出厂初始口令，请尽快修改" : "用户已修改");
}

bool web_auth_check(httpd_req_t *req)
{
    if (s_lock == NULL) {
        return false;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = (session_index(req) >= 0);
    xSemaphoreGive(s_lock);
    return ok;
}

bool web_auth_verify(const char *user, const char *pass)
{
    if (user == NULL || pass == NULL || s_lock == NULL) {
        return false;
    }

    char hash[HASH_HEX_LEN + 1];
    sha256_hex(pass, hash);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = (strcmp(user, WEB_AUTH_USER) == 0) && hash_equal(hash, s_pwd_hash);
    xSemaphoreGive(s_lock);
    return ok;
}

bool web_auth_verify_digest(const char *digest)
{
    if (digest == NULL || s_lock == NULL) {
        return false;
    }

    /* 云端下发的就是口令的 SHA-256 十六进制，长度对不上直接拒。
       不做大小写归一 —— 小程序那边算出来就是小写，
       放过大写等于凭空多出 16 种写法。 */
    if (strlen(digest) != HASH_HEX_LEN) {
        return false;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = hash_equal(digest, s_pwd_hash);
    xSemaphoreGive(s_lock);
    return ok;
}

bool web_auth_login(httpd_req_t *req, const char *user, const char *pass)
{
    if (user == NULL || pass == NULL || s_lock == NULL) {
        return false;
    }

    char hash[HASH_HEX_LEN + 1];
    sha256_hex(pass, hash);

    char token[TOKEN_HEX_LEN + 1] = { 0 };
    int64_t now = esp_timer_get_time();

    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* 还在锁定期里就直接拒掉，不给穷举留窗口 */
    if (now < s_lock_until_us) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "登录失败次数过多，暂时拒绝登录");
        return false;
    }

    bool ok = (strcmp(user, WEB_AUTH_USER) == 0) && hash_equal(hash, s_pwd_hash);

    if (!ok) {
        s_fail_count++;
        if (s_fail_count >= LOGIN_FAIL_LIMIT) {
            s_lock_until_us = now + (int64_t)LOGIN_LOCK_SEC * 1000000LL;
            s_fail_count = 0;
            ESP_LOGW(TAG, "连续登录失败 %d 次，锁定 %d 秒", LOGIN_FAIL_LIMIT, LOGIN_LOCK_SEC);
        }
        xSemaphoreGive(s_lock);
        return false;
    }

    s_fail_count = 0;

    /* 先清掉过期会话，再找空位；全满就复用最早的那一条 */
    int slot = -1;
    for (int i = 0; i < WEB_AUTH_SESSION_MAX; i++) {
        if (s_sessions[i].token[0] == '\0') {
            continue;
        }
        if (s_sessions[i].expire_us <= now) {
            s_sessions[i].token[0] = '\0';
            continue;
        }
        if (slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        slot = 0;
    }

    make_token(token);
    memcpy(s_sessions[slot].token, token, sizeof(token));
    s_sessions[slot].expire_us = now + (int64_t)WEB_AUTH_SESSION_TTL * 1000000LL;

    xSemaphoreGive(s_lock);

    /* Cookie 必须带 HttpOnly（脚本读不到）与 SameSite=Strict（跨站请求不带会话） */
    /* httpd_resp_set_hdr 只存指针、不拷贝字符串，
       这里的缓冲必须活到响应发出去为止 —— 栈上局部变量会在
       web_auth_login() 返回时就失效，浏览器收到的就是一个空 Cookie。 */
    static char cookie[160];
    snprintf(cookie, sizeof(cookie),
             "%s=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=%d",
             WEB_AUTH_COOKIE, token, WEB_AUTH_SESSION_TTL);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);

    ESP_LOGI(TAG, "登录成功");
    return true;
}

void web_auth_logout(httpd_req_t *req)
{
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int idx = session_index(req);
        if (idx >= 0) {
            s_sessions[idx].token[0] = '\0';
        }
        xSemaphoreGive(s_lock);
    }

    httpd_resp_set_hdr(req, "Set-Cookie",
                       WEB_AUTH_COOKIE "=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
    ESP_LOGI(TAG, "已退出登录");
}

bool web_auth_change_password(httpd_req_t *req, const char *new_pass)
{
    if (new_pass == NULL || s_lock == NULL) {
        return false;
    }
    if (strlen(new_pass) < PASSWORD_MIN_LEN) {
        return false;
    }
    (void)req;   /* 现在不需要认会话了，改完全部作废 */

    char new_hash[HASH_HEX_LEN + 1];
    char def_hash[HASH_HEX_LEN + 1];
    sha256_hex(new_pass, new_hash);
    sha256_hex(WEB_AUTH_DEFAULT_PASS, def_hash);

    /* 新口令就是初始口令时，「还在用初始口令」的标记要重新置上 */
    bool new_is_default = hash_equal(new_hash, def_hash);

    xSemaphoreTake(s_lock, portMAX_DELAY);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 失败: %s", esp_err_to_name(err));
        xSemaphoreGive(s_lock);
        return false;
    }

    err = nvs_set_str(h, NVS_KEY_PWD, new_hash);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY_DEF, new_is_default ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存新口令失败: %s", esp_err_to_name(err));
        xSemaphoreGive(s_lock);
        return false;
    }

    memcpy(s_pwd_hash, new_hash, sizeof(s_pwd_hash));
    s_pwd_is_default = new_is_default;

    /* 全部会话作废（含当前）。
       不校验旧口令之后，会话就是唯一的身份凭证：
       如果口令被别人改掉，这里必须把所有人（机主也一样）一起踢出去，
       机主下次操作会被弹回登录页，从而立刻发现异常。 */
    for (int i = 0; i < WEB_AUTH_SESSION_MAX; i++) {
        s_sessions[i].token[0] = '\0';
    }

    xSemaphoreGive(s_lock);

    /* 口令变了，云端那边的认证也就作废了：小程序必须用新口令重新认证一次。
       门禁本身（要不要拦未认证的云端下发）保持不变。 */
    aliyun_thing_cloud_auth_reset();

    ESP_LOGI(TAG, "管理口令已修改，全部会话已作废");
    return true;
}

bool web_auth_password_is_default(void)
{
    if (s_lock == NULL) {
        return true;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool def = s_pwd_is_default;
    xSemaphoreGive(s_lock);
    return def;
}

bool web_auth_reset_to_default(void)
{
    if (s_lock == NULL) {
        return false;
    }

    char default_hash[HASH_HEX_LEN + 1];
    sha256_hex(WEB_AUTH_DEFAULT_PASS, default_hash);

    xSemaphoreTake(s_lock, portMAX_DELAY);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 失败: %s", esp_err_to_name(err));
        xSemaphoreGive(s_lock);
        return false;
    }

    err = nvs_set_str(h, NVS_KEY_PWD, default_hash);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY_DEF, 1);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "恢复初始口令失败: %s", esp_err_to_name(err));
        xSemaphoreGive(s_lock);
        return false;
    }

    /* 内存里的哈希也要一起换掉，否则这次请求之后还会拿旧口令去比对 */
    memcpy(s_pwd_hash, default_hash, sizeof(s_pwd_hash));
    s_pwd_is_default = true;

    /* 全部会话作废。口令回到初始值之后还留着旧会话，
       等于「初始口令谁都能猜」这件事只对一部分人生效。 */
    for (int i = 0; i < WEB_AUTH_SESSION_MAX; i++) {
        s_sessions[i].token[0] = '\0';
    }

    xSemaphoreGive(s_lock);

    /* 口令回到初始值，云端认证同样作废 */
    aliyun_thing_cloud_auth_reset();

    ESP_LOGW(TAG, "管理口令已恢复为出厂初始口令，全部会话已作废");
    return true;
}
