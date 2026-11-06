/**
 * 小程序入口。
 *
 * 启动时用微信服务器的时间校正本地时钟 —— 阿里云对签名里的 Timestamp
 * 有时间窗限制，手机时钟不准会直接签名失败。
 *
 * 另外把本机沙箱里存的口令哈希读回来备用 —— 主页会用它静默认证，
 * 认证过了就直接进，看不到数据的话才把人送去登录页。
 */

'use strict';

var request = require('./utils/aliyun-request.js');
var config = require('./config/index.js');
var auth = require('./utils/auth.js');

/**
 * 构建版本号。
 *
 * WSL 里改完代码，Windows 侧的开发者工具常常收不到文件变更通知，
 * 跑的还是旧编译产物。控制台打印这行，看它就知道跑的是哪一版。
 * 改完界面就把它 +1。
 */
var BUILD = '2026-11-05-b';

App({
  globalData: {
    /** 云端配置（含 AccessKey），页面里可以直接读 */
    config: config
  },

  onLaunch: function () {
    console.log('[build] 版本:', BUILD);

    /* 先从本地沙箱把 AccessKey 读回来。
       wx.getStorageSync 是同步的，而 onLaunch 一定早于任何页面的 onLoad，
       所以页面读 config 时密钥已经就位。 */
    var fromStore = config.loadFromStorage();

    /* 沙箱里还没有、但 config/secret.js 能读到的话，把它搬进沙箱 ——
       这样以后就不用再依赖那个文件了（它在编译期的模块表里未必存在）。 */
    if (!fromStore && config.configured) {
      config.setAccessKey(config.accessKeyId, config.accessKeySecret);
      console.log('[config] 已把 config/secret.js 里的 AccessKey 搬进本机沙箱');
    }

    /* 只打印是否配好，不打印任何密钥内容 */
    console.log('[config] AccessKey 已配置:', config.configured,
                '| 来自本机沙箱:', fromStore,
                '| ProductKey:', config.productKey,
                '| DeviceName:', config.deviceName,
                '| 实例:', config.iotInstanceId || '(空)');

    /* 读回本机存的口令哈希。认证本身由主页做（它要决定「能不能看数据」），
       这里只负责把哈希读出来备用。 */
    auth.load();

    /* 启动阶段抛错 = App 没注册成功 = 所有页面都报
       "Page has not been registered yet"，看着像页面配置错了，
       其实是启动崩了。所以这里一律兜住。 */
    try {
      var p = request.syncServerTime();
      if (p && p.catch) {
        p.catch(function (e) {
          console.warn('[app] 校正服务器时间失败（不影响启动）:', e);
        });
      }
    } catch (e) {
      console.warn('[app] 校正服务器时间失败（不影响启动）:', e);
    }
  }
});
