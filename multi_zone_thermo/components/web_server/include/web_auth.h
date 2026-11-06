/*
 * web_auth —— 本地网页的登录与会话管理
 *
 * 这台设备是加热控制器：网页能直接吸合继电器、改目标温度、改设备三元组。
 * 所以除了配网页，其余页面和接口都必须先登录 —— 同一局域网里的任何人
 * 都不能直接控制加热器。
 *
 * 三条安全约定：
 *   - 口令只以 SHA-256 形式存 NVS，不存明文，也不回显给前端
 *   - 会话只存在内存里，设备重启即失效（宁可让人重新输一次口令，
 *     也不要让一份长期有效的令牌躺在 flash 里等着被人捡走）
 *   - Cookie 带 HttpOnly 与 SameSite=Strict，跨站请求根本带不上会话
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 固定的用户名（设备只有一套凭据，不区分多用户） */
#define WEB_AUTH_USER          "admin"

/** 出厂初始口令，登录后应当由用户改掉 */
#define WEB_AUTH_DEFAULT_PASS  "123456"

/** 会话有效期（秒）：7 天 */
#define WEB_AUTH_SESSION_TTL   (7 * 24 * 3600)

/** 同时有效的会话条数 */
#define WEB_AUTH_SESSION_MAX   4

/** 会话 Cookie 的名字 */
#define WEB_AUTH_COOKIE        "mzt_sid"

/**
 * 初始化：把口令哈希从 NVS 读出来，没有记录就用出厂初始口令。
 *
 * 必须在 httpd 启动之前调用（会话表要在有请求之前就绪）。
 */
void web_auth_init(void);

/**
 * 判断这个请求是不是已登录的会话。
 *
 * @param req 请求
 * @return true 表示已登录
 */
bool web_auth_check(httpd_req_t *req);

/**
 * 校验用户名与口令。
 *
 * @param user 用户名
 * @param pass 口令
 * @return true 表示正确
 */
bool web_auth_verify(const char *user, const char *pass);

/**
 * 校验云端下发的口令哈希。
 *
 * 小程序走阿里云云端，不经过网页，所以网页的会话对它无效。
 * 小程序把设备管理口令的 SHA-256 发下来，这里拿它跟当前口令的哈希比对 ——
 * 同一个值，所以小程序的密码和网页的密码天然是同一个。
 *
 * 比的是哈希而不是明文：明文不过云。
 *
 * @param digest 口令的 SHA-256 小写十六进制（64 字符）
 * @return true 表示与当前口令一致
 */
bool web_auth_verify_digest(const char *digest);

/**
 * 登录：校验通过就建一个会话，并把会话 Cookie 写进响应头。
 *
 * 连续多次失败会被暂时锁定，避免有人在线上穷举口令。
 *
 * @param req  用于下发 Set-Cookie
 * @param user 用户名
 * @param pass 口令
 * @return true 表示登录成功
 */
bool web_auth_login(httpd_req_t *req, const char *user, const char *pass);

/**
 * 退出登录：作废当前会话并清掉 Cookie。
 *
 * @param req 请求
 */
void web_auth_logout(httpd_req_t *req);

/**
 * 修改口令：写入新口令，并作废**全部**会话（含当前会话）。
 *
 * 不再要求旧口令 —— 已经登录本身就证明了身份。
 * 代价是「会话」成了唯一的身份凭证，所以改完之后必须把所有人一起踢出去：
 * 万一口令被别人改了，机主下次操作会被弹回登录页，立刻就能发现异常。
 *
 * @param req      请求
 * @param new_pass 新口令，至少 4 个字符
 * @return true 表示修改成功
 */
bool web_auth_change_password(httpd_req_t *req, const char *new_pass);

/**
 * 口令是否仍是出厂初始口令。
 *
 * 为真说明门禁等于没有 —— 初始口令是公开的，页面必须提示用户去改。
 */
bool web_auth_password_is_default(void);

/**
 * 把口令恢复成出厂初始口令，立即生效，不需要重启。
 *
 * 这是「忘了密码」时的救命通道：由物理长按 BOOT 键触发，
 * 所以调用方必须先确认这个请求确实来自设备旁边的人。
 *
 * 会把口令哈希写回 NVS、更新内存里的哈希，并作废**全部**会话 ——
 * 口令回到初始值之后还留着旧会话，等于「初始口令谁都能猜」只对一部分人生效。
 *
 * @return true 表示恢复成功
 */
bool web_auth_reset_to_default(void);

#ifdef __cplusplus
}
#endif
