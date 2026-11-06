/**
 * 合并默认配置与 AccessKey。
 *
 * AccessKey 有两个来源，优先级从高到低：
 *
 *   1. 小程序本地沙箱（wx.storage）—— 在「云端接入」页里填一次就记住。
 *      密钥不落任何文件，既不进小程序包，也不进 git。
 *   2. config/secret.js —— 历史做法，文件在开发者工具的模块表里才生效。
 *
 * 为什么要有第 1 条：secret.js 是「新增文件」时，微信开发者工具不一定
 * 会把它加进编译期的模块表（WSL 下的文件变更通知本来就不可靠），
 * 运行时会报 "module 'config/secret.js' is not defined"。
 * 密钥藏在一个「可能不存在」的文件里，这个坑就一直在。
 * 存进 wx.storage 不依赖任何文件，从根上消掉这个问题。
 */

'use strict';

var defaults = require('./default.js');

/* secret.js 可能不存在（它被 .gitignore 挡着），不能让它把整个小程序带崩 */
var local = {};
try {
  local = require('./secret.js');
} catch (e) {
  console.warn('[config] 没找到 config/secret.js，改用本机沙箱里的 AccessKey。',
              '可以在「云端接入」页里填一次。');
}

/** 本地沙箱里存 AccessKey 的键 */
var STORAGE_KEY = 'mzt_ak';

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

/** 重算「是否已配置」 */
function refreshConfigured() {
  config.configured = !!(config.accessKeyId && config.accessKeySecret);
}

refreshConfigured();

/**
 * 从本地沙箱读 AccessKey，读到就盖过文件里的值。
 *
 * wx.getStorageSync 是同步的，所以在 App.onLaunch 里调用即可 ——
 * onLaunch 一定早于任何页面的 onLoad，页面读 config 时已经就绪。
 *
 * @returns {boolean} 是否从沙箱里读到了
 */
config.loadFromStorage = function () {
  if (typeof wx === 'undefined' || !wx.getStorageSync) {
    return false;
  }
  try {
    var saved = wx.getStorageSync(STORAGE_KEY);
    if (saved && saved.accessKeyId && saved.accessKeySecret) {
      config.accessKeyId = saved.accessKeyId;
      config.accessKeySecret = saved.accessKeySecret;
      refreshConfigured();
      return true;
    }
  } catch (e) {
    console.warn('[config] 读本地沙箱失败:', e);
  }
  return false;
};

/**
 * 把 AccessKey 存进本地沙箱，并立即生效。
 *
 * @param {string} id AccessKeyId
 * @param {string} secret AccessKeySecret
 */
config.setAccessKey = function (id, secret) {
  config.accessKeyId = id || '';
  config.accessKeySecret = secret || '';
  refreshConfigured();

  if (typeof wx !== 'undefined' && wx.setStorageSync) {
    wx.setStorageSync(STORAGE_KEY, {
      accessKeyId: config.accessKeyId,
      accessKeySecret: config.accessKeySecret
    });
  }
};

/**
 * 清除本地沙箱里的 AccessKey。
 */
config.clearAccessKey = function () {
  config.accessKeyId = '';
  config.accessKeySecret = '';
  refreshConfigured();

  if (typeof wx !== 'undefined' && wx.removeStorageSync) {
    wx.removeStorageSync(STORAGE_KEY);
  }
};

module.exports = config;
