/**
 * 合并默认配置与本地密钥配置。
 *
 * 小程序的 require 是编译期静态解析的，secret.js 必须存在才能编译 ——
 * 新克隆仓库先 `cp config/secret.example.js config/secret.js`。
 * 值为空字符串时程序照常启动，只是请求会明确报「未配置 AccessKey」。
 */

'use strict';

var defaults = require('./default.js');
var local = require('./secret.js');

var config = {};
var key;

for (key in defaults) {
  config[key] = defaults[key];
}

for (key in local) {
  if (local[key] !== undefined && local[key] !== null && local[key] !== '') {
    config[key] = local[key];
  }
}

/** AccessKey 是否已经填好 */
config.configured = !!(config.accessKeyId && config.accessKeySecret);

module.exports = config;
