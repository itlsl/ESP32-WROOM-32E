/**
 * 阿里云 AccessKey 配置模板。
 *
 * 用法：复制成 secret.js，把 AccessKeyId / AccessKeySecret 填进去。
 * secret.js 已在 .gitignore 里，不会进版本库。
 *
 * 值留空字符串是有意的 —— 空着就是「未配置」，小程序照常启动，
 * 页面上会显示「未配置 AccessKey」。别写「在这里填……」这种占位文字：
 * 非空字符串会被当成已配置，拿占位符去签名只会得到一个看不懂的报错。
 *
 * 建议在阿里云 RAM 里只授予这两个 action：
 *   iot:QueryDevicePropertyStatus
 *   iot:SetDeviceProperty
 */

'use strict';

module.exports = {
  accessKeyId: '',
  accessKeySecret: ''
};
