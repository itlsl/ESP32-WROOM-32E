/**
 * 阿里云接入的非敏感配置。
 *
 * AccessKeyId / AccessKeySecret 放在 config/secret.js（该文件不入库）。
 */

'use strict';

module.exports = {
  /** 地域：设备所在的公共实例在华东2 */
  regionId: 'cn-shanghai',

  /** OpenAPI 域名，注意与设备的 MQTT 接入点不是一回事 */
  endpoint: 'iot.cn-shanghai.aliyuncs.com',

  /** 物联网实例 ID，控制台「实例概览」页可查；没有就留空字符串 */
  iotInstanceId: 'iot-06z00ib7yk3zhca',

  /** 设备三元组里的 ProductKey */
  productKey: 'k26mfdknpS0',

  /** 设备三元组里的 DeviceName */
  deviceName: 'SmartHub6-2',

  /** 轮询间隔（毫秒）。设备每 5 秒上报一次，快照滞后最多 5 秒 */
  pollIntervalMs: 4000,

  /** 单次请求超时（毫秒） */
  requestTimeoutMs: 10000
};
