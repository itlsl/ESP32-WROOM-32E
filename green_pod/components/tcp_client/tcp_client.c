/*
 * tcp_client —— 连本地终端（RK3562）的 TCP 客户端
 *
 * 只做传输：建立连接、按行分帧、收发字节。
 * 帧里是什么由 tcp_thing 负责，这里不解析 JSON。
 *
 * TCP 是字节流，粘包与拆包必须在这一层解决掉：
 * 收进缓冲区里按 '\n' 切，一行一帧交给上层；发送时补上结尾 '\n'。
 */

#include "tcp_client.h"

#include <errno.h>
#include <string.h>

#include "sdkconfig.h"

#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#define TAG "tcp_client"

/** 单次 recv 的块大小 */
#define RECV_CHUNK 512

/** 连接的 TCP 超时（毫秒） */
#define CONNECT_TIMEOUT_MS 5000

/** 收帧的超时：超过这么久没收到任何数据，判定对端已失联 */
#define RECV_TIMEOUT_SEC 60

/** 重连退避：起始 1 秒，翻倍到 30 秒封顶 */
#define RECONNECT_MIN_MS 1000
#define RECONNECT_MAX_MS 30000

/** WiFi 拿到 IP 的轮询间隔 */
#define WAIT_IP_INTERVAL_MS 1000

/** STA 网络接口的 ifkey，与 ESP-IDF 的 esp_netif_defaults.h 一致 */
#define STA_IF_KEY "WIFI_STA_DEF"

static tcp_client_line_handler_t s_handler;
static tcp_client_event_handler_t s_event_handler;
static volatile bool s_connected;
static int s_fd = -1;
static SemaphoreHandle_t s_send_lock;

/* 行缓冲区：只在读循环这一个任务里用，放静态区省栈 */
static char s_line[TCP_CLIENT_FRAME_MAX + 1];

void tcp_client_set_line_handler(tcp_client_line_handler_t handler)
{
    s_handler = handler;
}

void tcp_client_set_event_handler(tcp_client_event_handler_t handler)
{
    s_event_handler = handler;
}

bool tcp_client_is_connected(void)
{
    return s_connected;
}

bool tcp_client_disconnect(void)
{
    if (!s_connected || s_fd < 0) {
        return false;
    }
    /* 用 shutdown 而不是 close：close 掉别的线程正在用的 fd 有竞态，
       shutdown 会让读循环立刻收到「对端关闭」，由它去做真正的 close。 */
    shutdown(s_fd, SHUT_RDWR);
    s_connected = false;
    return true;
}

/**
 * 等 WiFi 拿到 IP。
 *
 * ESP32 是 STA 客户端，IP 由路由器分配；没 IP 就没法主动连终端。
 * 这里阻塞等待，不做无谓的重连尝试。
 *
 * netif 是 wifi_prov 启动时才创建的，所以每轮都重新取一次句柄 ——
 * 一开始取到的会是 NULL，等配网组件把 STA 建起来就自动接上了。
 */
static void wait_for_sta_ip(void)
{
    while (1) {
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey(STA_IF_KEY);
        esp_netif_ip_info_t ip;

        if (netif != NULL &&
            esp_netif_get_ip_info(netif, &ip) == ESP_OK &&
            ip.ip.addr != 0) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(WAIT_IP_INTERVAL_MS));
    }
}

/**
 * 建一次到终端的 TCP 连接。
 * @return 套接字 fd；失败返回 -1
 */
static int connect_to_terminal(void)
{
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)CONFIG_GP_TERMINAL_PORT);

    if (inet_pton(AF_INET, CONFIG_GP_TERMINAL_IP, &addr.sin_addr) != 1) {
        ESP_LOGE(TAG, "终端 IP 非法: %s", CONFIG_GP_TERMINAL_IP);
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        ESP_LOGE(TAG, "创建套接字失败: %s", strerror(errno));
        return -1;
    }

    struct timeval tv;
    tv.tv_sec = CONNECT_TIMEOUT_MS / 1000;
    tv.tv_usec = (CONNECT_TIMEOUT_MS % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    tv.tv_sec = RECV_TIMEOUT_SEC;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGW(TAG, "连接终端 %s:%d 失败: %s",
                 CONFIG_GP_TERMINAL_IP, CONFIG_GP_TERMINAL_PORT, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/**
 * 读帧循环：把收到的字节按 '\n' 切成整帧交给上层。
 * @param fd 连接套接字
 */
static void read_loop(int fd)
{
    char chunk[RECV_CHUNK];
    size_t used = 0;

    while (1) {
        int n = recv(fd, chunk, sizeof(chunk), 0);
        if (n == 0) {
            ESP_LOGW(TAG, "终端关闭了连接");
            return;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* 读超时：对端长时间没说话，连接多半已经废了，重连去 */
                ESP_LOGW(TAG, "终端 %d 秒没有响应，断开重连", RECV_TIMEOUT_SEC);
                return;
            }
            ESP_LOGW(TAG, "接收失败: %s", strerror(errno));
            return;
        }

        for (int i = 0; i < n; i++) {
            char ch = chunk[i];

            /* 容错：有些工具会用 CRLF 行尾，把 '\r' 丢掉 */
            if (ch == '\r') {
                continue;
            }
            if (ch == '\n') {
                s_line[used] = '\0';
                if (s_handler != NULL) {
                    s_handler(s_line);
                }
                used = 0;
                continue;
            }
            if (used >= TCP_CLIENT_FRAME_MAX) {
                ESP_LOGE(TAG, "帧超过 %d 字节，断开连接", TCP_CLIENT_FRAME_MAX);
                return;
            }
            s_line[used++] = ch;
        }
    }
}

bool tcp_client_send_line(const char *line)
{
    if (!s_connected || s_fd < 0 || line == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_send_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "发送锁获取超时");
        return false;
    }

    size_t len = strlen(line);
    bool ok = (send(s_fd, line, len, 0) == (int)len) &&
              (send(s_fd, "\n", 1, 0) == 1);

    xSemaphoreGive(s_send_lock);

    if (!ok) {
        ESP_LOGW(TAG, "发送失败");
        s_connected = false;
    }
    return ok;
}

/**
 * 客户端任务主体：连上 → 读帧 → 断了退避重连，循环往复。
 */
static void client_task(void *arg)
{
    (void)arg;
    uint32_t backoff = RECONNECT_MIN_MS;

    while (1) {
        wait_for_sta_ip();

        int fd = connect_to_terminal();
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(backoff));
            backoff = (backoff * 2 > RECONNECT_MAX_MS) ? RECONNECT_MAX_MS : backoff * 2;
            continue;
        }

        s_fd = fd;
        s_connected = true;
        backoff = RECONNECT_MIN_MS;
        ESP_LOGI(TAG, "已连接终端 %s:%d", CONFIG_GP_TERMINAL_IP, CONFIG_GP_TERMINAL_PORT);
        if (s_event_handler != NULL) {
            s_event_handler(true);
        }

        read_loop(fd);

        s_connected = false;
        s_fd = -1;
        close(fd);
        if (s_event_handler != NULL) {
            s_event_handler(false);
        }
        ESP_LOGW(TAG, "与终端断开，%u ms 后重连", backoff);
        vTaskDelay(pdMS_TO_TICKS(backoff));
        backoff = (backoff * 2 > RECONNECT_MAX_MS) ? RECONNECT_MAX_MS : backoff * 2;
    }
}

esp_err_t tcp_client_start(void)
{
    if (s_send_lock == NULL) {
        s_send_lock = xSemaphoreCreateMutex();
        if (s_send_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    BaseType_t ok = xTaskCreate(client_task, "tcp_client", 4096, NULL, 5, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "客户端任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
