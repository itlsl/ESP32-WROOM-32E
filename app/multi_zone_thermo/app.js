/**
 * 小程序入口。
 *
 * 启动时用微信服务器的时间校正本地时钟 —— 阿里云对签名里的 Timestamp
 * 有时间窗限制，手机时钟不准会直接签名失败。
 */

'use strict';

var request = require('./utils/aliyun-request.js');
var config = require('./config/index.js');

/**
 * 构建版本号。
 *
 * WSL 里改完代码，Windows 侧的开发者工具常常收不到文件变更通知，
 * 跑的还是旧编译产物。控制台打印这行，看它就知道跑的是哪一版。
 * 改完界面就把它 +1。
 */
var BUILD = '2026-11-01-a';

App({
  globalData: {
    /** 云端配置（含 AccessKey），页面里可以直接读 */
    config: config
  },

  onLaunch: function () {
    console.log('[build] 版本:', BUILD);

    /* 只打印是否配好，不打印任何密钥内容 */
    console.log('[config] AccessKey 已配置:', config.configured,
                '| ProductKey:', config.productKey,
                '| DeviceName:', config.deviceName,
                '| 实例:', config.iotInstanceId || '(空)');

    request.syncServerTime();
  }
});
