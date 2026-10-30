/*
 * bemfa_timer —— 巴法云定时任务同步
 *
 * 巴法云的定时表存在**云端**（APP 直接读写那张表），MQTT 通道上只传「到点执行」
 * 的 on/off，不传表的增删 —— 实测在 APP 里加定时、删定时，设备一个报文都收不到
 * （订了控制主题、主题所在命名空间、主题下所有子层级，三个入口全守着，零报文）。
 *
 * 所以 web 端与 APP 端的定时要同步，只能走巴法云的定时 HTTP 接口：
 *
 *   POST .../addTime      加一条定时
 *   GET  .../timeList     拉全部定时
 *   POST .../deleteTime   删一条
 *   POST .../enableTime   启用一条
 *   POST .../disableTime  停用一条
 *
 * 本组件只负责把云端定时表与本地 scheduler 任务表对平，
 * 定时到点执行是 scheduler 的事。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "scheduler.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 注入巴法云身份与主题。
 *
 * 私钥由 main 持有（main/bemfa_key.h，不入 git），不跨组件暴露。
 *
 * @param private_key 巴法云私钥
 * @param topic       控制主题，如 "5h70D7en6010"
 * @return ESP_OK 成功
 */
esp_err_t bemfa_timer_set_credentials(const char *private_key, const char *topic);

/**
 * 设置「外网是否可用」的判断函数。
 *
 * 不设的话同步任务照常发请求；设了的话，只有判断为在线时才发。
 * 理由：外网不通时连接会中途失败，而 lwIP 在这种情况下有一个已知的
 * 信号量误用崩溃（连接被中止后，TCP/IP 线程还会拿晚到的连接事件去唤醒
 * 已经释放的 select 信号量）—— 见 esp-idf issue #242 / #14957。
 *
 * @param fn 判断函数，返回 true 表示外网可用；可传 NULL 取消
 */
void bemfa_timer_set_online_check(bool (*fn)(void));

/**
 * 启动同步任务：每 60 秒拉一次云端定时表，与本地任务表对齐。
 *
 * @return ESP_OK 成功
 */
esp_err_t bemfa_timer_start(void);

/**
 * 新增一条定时：先推云端，再落到本地。
 *
 * 云端推不上去（没网）时仍然会落到本地（cloud_id 留 0），
 * 等网络恢复后由同步任务补推 —— 局域网内照样能加定时。
 *
 * @param task 定时内容
 * @return ESP_OK 成功
 */
esp_err_t bemfa_timer_add(const sched_task_t *task);

/**
 * 删除一条定时：先删云端，成功后才删本地。
 *
 * 顺序不能反 —— 反过来的话，删本地但云端还在，同步时会被当成
 * 「APP 新加的」又加回来。
 *
 * @param index 本地任务序号
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 序号越界
 */
esp_err_t bemfa_timer_remove(int index);

/**
 * 启用或停用一条定时：先改云端，成功后才改本地。
 *
 * @param index   本地任务序号
 * @param enabled true 启用，false 停用
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 序号越界
 */
esp_err_t bemfa_timer_set_enabled(int index, bool enabled);

#ifdef __cplusplus
}
#endif
