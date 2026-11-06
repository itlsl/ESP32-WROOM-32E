/**
 * 登录页：输入设备管理口令。
 *
 * 小程序是整个锁住的 —— 不登录就看不到温度、也改不了设置。
 * 主页启动时先拿本机存的口令静默试一次，成功就直接进；
 * 试不过（没存过、或者设备那边改了密码）才要人来输。
 *
 * 口令跟设备网页里那个是同一个 —— 设备 NVS 里只有一份哈希，
 * 网页和小程序都比它。下发的是哈希，明文不过云。
 *
 * 口令输错时设备会拒绝并回读 authOk=false，这里提示后留在页面上，
 * 用户改完再输一次（设备上一次认证失败不锁定，与网页的登录锁定不同）。
 */

'use strict';

var auth = require('../../utils/auth.js');
var config = require('../../config/index.js');

Page({
  data: {
    pwd: '',
    showPwd: false,
    busy: false,
    msg: '',
    tip: '',
    tipKind: '',
    configured: true
  },

  onLoad: function (query) {
    var msg = (query && query.msg) ? decodeURIComponent(query.msg) : '';

    this.setData({ msg: msg });
  },

  onShow: function () {
    /* 用户可能刚在「云端接入」页填了 AccessKey，切回来要重新看一眼 */
    this.setData({ configured: !!config.configured });
    this._silent();
  },

  /**
   * 用本机存的口令静默认证一次。
   *
   * 存过就直接进（不用每次都输）；没存过或设备不认，才要人来输。
   * 从「云端接入」页回来时会再跑一遍 —— 那时可能刚把 AccessKey 配好。
   */
  _silent: function () {
    var self = this;

    if (this._silentDone) {
      return;
    }
    if (!config.configured) {
      this.setData({
        configured: false,
        tip: '还没配置 AccessKey，先去「云端接入」页填一次',
        tipKind: 'err'
      });
      return;
    }

    this._silentDone = true;
    this.setData({ configured: true, tip: '', tipKind: '' });

    auth.trySilent().then(function (ok) {
      if (ok) {
        self._go();
      } else {
        self.setData({ tip: '请输入设备管理密码', tipKind: '' });
      }
    });
  },

  /** 输入口令 */
  onPwd: function (e) {
    this.setData({
      pwd: e.detail.value,
      tip: '',
      tipKind: ''
    });
  },

  /** 显示 / 隐藏密码 */
  onTogglePwd: function () {
    this.setData({ showPwd: !this.data.showPwd });
  },

  /** 登录 */
  onLogin: function () {
    var self = this;

    if (this.data.busy) {
      return;
    }
    if (!this.data.configured) {
      return;
    }
    if (!this.data.pwd) {
      this.setData({ tip: '请输入设备管理密码', tipKind: 'err' });
      return;
    }

    this.setData({ busy: true, tip: '正在验证…', tipKind: '' });

    auth.login(this.data.pwd).then(function (ok) {
      if (!ok) {
        self.setData({ busy: false, tip: '密码不正确，请重新输入', tipKind: 'err' });
        return;
      }
      self.setData({ busy: false, tip: '已登录', tipKind: 'ok' });
      self._go();
    }).catch(function (err) {
      var code = String((err && err.code) || '');
      var msg = (err && (err.message || err.code)) || '验证失败';

      /* 云端物模型里还没发布 authPwd 属性时，平台会把这条下发整个拒掉 */
      if (code.indexOf('PropertyNotFound') >= 0 || code.indexOf('iot.prod') >= 0) {
        msg = '云端物模型里还没有 authPwd 属性，设备暂时不支持云端登录';
      }

      self.setData({
        busy: false,
        tip: msg,
        tipKind: 'err'
      });
    });
  },

  /** 去「云端接入」页配 AccessKey */
  onCloud: function () {
    wx.navigateTo({ url: '/pages/cloud/cloud' });
  },

  /**
   * 登录成功，进主面板。
   *
   * 登录页一般是被 redirectTo / reLaunch 换进来的，栈里没有上一页，
   * 就 reLaunch 回主页。要是还有上一页（比如从别的页 push 过来的），
   * 就退回去。
   */
  _go: function () {
    var pages = getCurrentPages();

    if (pages.length > 1) {
      wx.navigateBack();
      return;
    }
    wx.reLaunch({ url: '/pages/index/index' });
  }
});
