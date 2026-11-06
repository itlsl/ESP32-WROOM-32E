/*
 * aliyun_thing —— 阿里云物模型（TSL）与设备内部状态的映射层
 *
 * 设备侧的唯一状态源是 zone_ctrl（温控状态机）和 scheduler（定时表）。
 * 本组件只做翻译：把 zone_ctrl / scheduler 的状态打包成 ALINK JSON 上报，
 * 把云端下发的属性写回 zone_ctrl / scheduler。
 *
 * 物模型对应关系：
 *   targetTemp   float  读写  整机目标温度（℃）
 *   powerSwitch  bool   读写  总开关
 *   mode         int    读写  运行模式 0自动/2制冷/3制热/4通风/5节能
 *   maxTarget    float  读写  目标温度上限（℃）
 *   enabledMask  int    读写  启用哪些温室，bit0~bit5
 *   temp1~temp6  float  只读  各路当前温度（℃）
 *   heater1~6    bool   只读  各路继电器实际吸合状态
 *   manual1~6    int    读写  手动接管 0自动/1强制加热/2强制断开
 *   schedule     array  读写  定时表，最多 8 条
 *   authPwd      text   读写  云端认证口令（SHA-256 十六进制），**设备只校验、绝不上报**
 *   authOk       bool   只读  本次开机是否已通过云端认证
 *
 * heater（实际状态）与 manual（接管指令）必须分开：
 * 若把 heater 做成可写，App 写「关」之后设备仍会因温度低于目标而吸合，
 * 回读又是「开」，写与读互相打架。
 *
 * 云端认证（authPwd / authOk）：
 * 小程序走的是阿里云 OpenAPI，不经过设备的网页，所以网页那套登录对它是无效的 ——
 * 拿到 RAM AK 的人可以直接改目标温度，等于把加热器交出去。
 * 这里让小程序把设备管理口令的哈希发下来，设备比对 NVS 里存的那个哈希：
 *   - 相同 → 本次开机内放行云端下发
 *   - 不同 → 整条报文拒绝，小程序提示密码错误、重新输入
 * 口令哈希与网页登录用的是同一个值（NVS mzt_auth/pwd），所以两边密码天然一致。
 *
 * authPwd 绝不能被上报：一旦回显，AK 持有者一次 QueryDevicePropertyStatus
 * 就能把口令哈希读走，门禁等于没有。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 校验云端下发的口令哈希的回调。
 *
 * 口令的哈希由 web_server 组件持有（它才是口令的存储方），本组件不碰口令，
 * 只负责把收到的哈希交给它比对。web_server 启动时注册进来。
 *
 * @param digest 云端下发的口令哈希（SHA-256 小写十六进制，64 字符）
 * @return true 表示与设备当前口令一致
 */
typedef bool (*aliyun_digest_check_t)(const char *digest);

/**
 * 注册口令哈希校验回调。
 *
 * 不注册就等于所有云端下发都判为「口令不符」而被拒 —— 所以必须在
 * web_server 起来之后、连上云端之前注册好。
 *
 * @param fn 校验回调
 */
void aliyun_thing_set_digest_checker(aliyun_digest_check_t fn);

/**
 * 作废本次开机的云端认证。
 *
 * 改了管理口令之后要调它：云端那边的旧口令已经不算数了，
 * 小程序必须用新口令重新认证一次。
 */
void aliyun_thing_cloud_auth_reset(void);

/**
 * 云端认证是否已启用（门禁已上锁）。
 *
 * 第一次认证成功之后才启用并持久化：这样云端物模型还没发布新属性时，
 * 设备行为跟以前完全一样，不会把用户堵死。
 *
 * @return true 表示未认证的云端下发会被拒绝
 */
bool aliyun_thing_cloud_gate_enabled(void);

/**
 * 初始化物模型映射层：注册云端下行报文的处理回调。
 *
 * @return ESP_OK 成功
 */
esp_err_t aliyun_thing_init(void);

/**
 * 上报一次全部物模型属性。
 *
 * 整个设备的所有属性打包成一条 ALINK JSON 发出去，不要一个属性一条 ——
 * 云端对单设备的上报频率有限制。
 *
 * @return ESP_OK 成功；未连接返回 ESP_ERR_INVALID_STATE
 */
esp_err_t aliyun_thing_report(void);

#ifdef __cplusplus
}
#endif
