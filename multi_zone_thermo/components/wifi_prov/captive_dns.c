/*
 * captive_dns —— captive portal 的 DNS 劫持
 *
 * 手机连上配网热点后，系统会解析 captive.apple.com 之类的域名来判断
 * "这个网络是否需要登录"。AP 上没有 DNS 服务器时，探测请求根本发不出去，
 * 系统只会提示"无法访问互联网"，不会跳到我们的配网页面。
 *
 * 这里起一个只监听 192.168.4.1:53 的 DNS 服务器，把所有 A 记录查询都
 * 应答成 192.168.4.1 —— 探测请求因此落到我们的 httpd 上，那里会 302
 * 到配网页（见 web_server 的 captive_portal_handler）。
 *
 * 只在配网模式期间运行，且绑定具体的 AP 地址，不会劫持设备自己
 * 连上路由器之后的域名解析。
 */

#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

#include "captive_dns.h"

#define TAG         "captive_dns"
#define DNS_PORT    53
#define DNS_TTL     60
#define DNS_MAX_PKT 512
#define DNS_TYPE_A  1
#define DNS_TYPE_ANY 255

static volatile bool s_running;
static volatile int  s_fd = -1;

/** 从报文里取一个 16 位大端整数 */
static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

/**
 * 算出第一个 question 段的长度（含 qname/qtype/qclass）。
 * 解析不出就返回 0。
 */
static int question_len(const uint8_t *buf, int len)
{
    if (len < 12) {
        return 0;
    }
    int off = 12;
    while (off < len) {
        uint8_t l = buf[off];
        if (l == 0) {           /* 名字结束 */
            off++;
            break;
        }
        if ((l & 0xC0) == 0xC0) {   /* 压缩指针 */
            off += 2;
            break;
        }
        off += l + 1;
    }
    if (off + 4 > len) {
        return 0;
    }
    return off + 4 - 12;
}

/**
 * 处理一条 DNS 查询并把应答发回去。
 *
 * 只对 A / ANY 查询补一条指向本机的 A 记录，其它类型原样回一个空应答。
 */
static void handle_query(const uint8_t *req, int len,
                         uint8_t *resp, int resp_size,
                         struct sockaddr_in *from, socklen_t from_len)
{
    int qlen = question_len(req, len);
    if (qlen == 0 || 12 + qlen + 16 > resp_size) {
        return;
    }
    uint16_t qtype = rd16(req + 12 + qlen - 4);

    int n = 12;
    memcpy(resp, req, 12);
    resp[2] = 0x81;    /* QR=1 应答, RD 保留 */
    resp[3] = 0x80;    /* RA=1, RCODE=0 */
    resp[6] = 0;
    resp[7] = 0;       /* ANCOUNT 先置 0 */
    memcpy(resp + n, req + 12, qlen);
    n += qlen;

    /* 只对 A / ANY 查询补一条 A 记录，指向我们自己 */
    if (qtype == DNS_TYPE_A || qtype == DNS_TYPE_ANY) {
        resp[7] = 1;
        resp[n++] = 0xC0;    /* 名字用指针指向 question */
        resp[n++] = 0x0C;
        resp[n++] = 0x00;    /* type  = A */
        resp[n++] = 0x01;
        resp[n++] = 0x00;    /* class = IN */
        resp[n++] = 0x01;
        resp[n++] = 0x00;    /* TTL */
        resp[n++] = 0x00;
        resp[n++] = 0x00;
        resp[n++] = (DNS_TTL >> 8) & 0xFF;
        resp[n++] = DNS_TTL & 0xFF;
        resp[n++] = 0x00;    /* RDLENGTH = 4 */
        resp[n++] = 0x04;
        resp[n++] = 192;
        resp[n++] = 168;
        resp[n++] = 4;
        resp[n++] = 1;
    }

    sendto(s_fd, resp, n, 0, (struct sockaddr *)from, from_len);
}

/**
 * DNS 服务器任务：绑定 192.168.4.1:53，循环收查询并应答。
 *
 * AP 的 IP 由 DHCP 分配，可能在任务起来时还没就位，绑定失败就每秒重试。
 */
static void dns_task(void *arg)
{
    uint8_t req[DNS_MAX_PKT];
    uint8_t resp[DNS_MAX_PKT];
    struct sockaddr_in from;
    socklen_t from_len = sizeof(from);

    /* AP 的 IP 可能还没分配，bind 失败就重试一会儿 */
    int fd = -1;
    for (int i = 0; i < 20 && s_running; i++) {
        fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        struct sockaddr_in local;
        memset(&local, 0, sizeof(local));
        local.sin_family = AF_INET;
        local.sin_port = htons(DNS_PORT);
        local.sin_addr.s_addr = inet_addr(CAPTIVE_DNS_AP_IP);
        if (bind(fd, (struct sockaddr *)&local, sizeof(local)) == 0) {
            break;
        }
        ESP_LOGW(TAG, "绑定 %s:%d 失败，重试", CAPTIVE_DNS_AP_IP, DNS_PORT);
        close(fd);
        fd = -1;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    if (fd < 0) {
        ESP_LOGE(TAG, "DNS 服务器启动失败");
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    s_fd = fd;
    ESP_LOGI(TAG, "DNS 服务器已监听 %s:%d（所有 A 查询指向本机）",
             CAPTIVE_DNS_AP_IP, DNS_PORT);

    while (s_running) {
        from_len = sizeof(from);
        int len = recvfrom(s_fd, req, sizeof(req), 0,
                            (struct sockaddr *)&from, &from_len);
        if (len < 12) {
            continue;
        }
        handle_query(req, len, resp, sizeof(resp), &from, from_len);
    }

    close(s_fd);
    s_fd = -1;
    vTaskDelete(NULL);
}

/** 启动 DNS 劫持服务器（已在跑则忽略） */
void captive_dns_start(void)
{
    if (s_running) {
        return;
    }
    s_running = true;
    xTaskCreate(dns_task, "captive_dns", 4096, NULL, 4, NULL);
}

/** 停止 DNS 劫持服务器 */
void captive_dns_stop(void)
{
    s_running = false;
    if (s_fd >= 0) {
        shutdown(s_fd, SHUT_RDWR);
        close(s_fd);
        s_fd = -1;
    }
}

/**
 * 自检：发一条 A 查询给本机，检查应答里是否真的带了一条指向 192.168.4.1 的 A 记录。
 *
 * @return 自检通过返回 true
 */
bool captive_dns_selftest(void)
{
    static const uint8_t query[] = {
        0x12, 0x34,             /* 事务 ID */
        0x01, 0x00,             /* 标准查询，递归 */
        0x00, 0x01,             /* QDCOUNT = 1 */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x07, 'c', 'a', 'p', 't', 'i', 'v', 'e',
        0x03, 'c', 'o', 'm',
        0x00,                   /* 名字结束 */
        0x00, 0x01,             /* QTYPE = A */
        0x00, 0x01,             /* QCLASS = IN */
    };

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        return false;
    }

    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(DNS_PORT);
    dst.sin_addr.s_addr = inet_addr(CAPTIVE_DNS_AP_IP);

    if (sendto(fd, query, sizeof(query), 0,
               (struct sockaddr *)&dst, sizeof(dst)) < 0) {
        close(fd);
        return false;
    }

    uint8_t resp[DNS_MAX_PKT];
    int len = recv(fd, resp, sizeof(resp), 0);
    close(fd);
    if (len < 16) {
        return false;
    }

    /* 应答里必须有一条 A 记录，指向 192.168.4.1 */
    uint16_t ancount = rd16(resp + 6);
    if (ancount < 1) {
        return false;
    }
    return resp[len - 4] == 192 && resp[len - 3] == 168 &&
           resp[len - 2] == 4 && resp[len - 1] == 1;
}
