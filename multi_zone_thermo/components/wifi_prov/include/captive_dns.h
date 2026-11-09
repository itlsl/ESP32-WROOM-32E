/*
 * captive_dns —— captive portal 的 DNS 劫持
 *
 * 只在配网模式（SoftAP 开着）期间运行：把手机发来的所有 A 记录查询
 * 都应答成配网热点自身的地址，好让手机的"是否需要登录"探测落到配网页。
 *
 * 必须绑定热点自身的地址而不是 0.0.0.0：绑到通配地址会把设备自己连上
 * 路由器之后的域名解析也一起劫持掉（云端域名就解析不了了）。
 */

#pragma once

#include <stdbool.h>

#include "wifi_prov.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 配网热点自身的地址，DNS 劫持目标与之相同 */
#define CAPTIVE_DNS_AP_IP  WIFI_PROV_AP_IP

/** 启动 DNS 劫持服务器（幂等） */
void captive_dns_start(void);

/** 停止 DNS 劫持服务器 */
void captive_dns_stop(void);

/** 自检：发一个 A 查询看能否被正确应答成热点自身的地址 */
bool captive_dns_selftest(void);

#ifdef __cplusplus
}
#endif
