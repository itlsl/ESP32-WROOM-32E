/**
 * 阿里云 AccessKey 配置模板。
 *
 * 用法：复制成 secret.js，把 AccessKeyId / AccessKeySecret 填进去。
 * secret.js 已在 .gitignore 里，不会进版本库。
 *
 * 建议在阿里云 RAM 里只授予这两个 action：
 *   iot:QueryDevicePropertyStatus
 *   iot:SetDeviceProperty
 */

'use strict';

module.exports = {
  accessKeyId: '在这里填 AccessKeyId',
  accessKeySecret: '在这里填 AccessKeySecret'
};
