/**
 * 设置页：目标温度上限 + 各功能入口。
 *
 * 版式与固件网页的设置页一致：最高温度单独一行（− 值 + 同排），
 * 下面一张卡列出各功能入口。接入信息挪到「云端接入」子页。
 */

'use strict';

var iot = require('../../utils/iot-api.js');
var props = require('../../utils/props.js');
var auth = require('../../utils/auth.js');

/**
 * 下发后多久拉一次快照校准（毫秒）。
 *
 * 实测云端约 600ms 就能读到设备回读的新值，不必等 5 秒的上报周期。
 */
var CONFIRM_DELAY_MS = 1200;

Page({
  data: {
    maxTargetText: '--',
    targetText: '--',
    atLimit: false,
    busy: false,
    online: false,
    errorMsg: ''
  },

  _loading: false,

  /** 待设备确认的乐观值，null 表示没有 */
  _pending: null,

  onShow: function () {
    this._load();
  },

  /** 拉一次快照 */
  _load: function () {
    var self = this;

    if (this._loading) {
      return;
    }
    this._loading = true;

    iot.querySnapshot().then(function (snap) {
      self._loading = false;

      /* 乐观值：设备还没回读时继续显示用户点的值，
         设备报回真实值后自动收掉。 */
      var maxTarget = snap.maxTarget;
      if (self._pending !== null && snap.maxTarget !== self._pending) {
        self._pending = null;
      }
      if (self._pending !== null) {
        maxTarget = self._pending;
      }

      self.setData({
        online: true,
        errorMsg: ''
      });
      self._paint(maxTarget, snap.target === null ? '--' : snap.target.toFixed(0));
    }).catch(function (err) {
      self._loading = false;
      self.setData({
        online: false,
        errorMsg: (err && (err.message || err.code)) || '请求失败'
      });
    });
  },

  /** 目标温度上限加减 */
  onStep: function (e) {
    var self = this;
    var delta = Number(e.currentTarget.dataset.delta);
    var current = Number(this.data.maxTargetText);

    if (this.data.busy || !isFinite(current) || this.data.maxTargetText === '--') {
      return;
    }

    var next = current + delta;
    if (next < 0 || next > props.TARGET_MAX_LIMIT) {
      return;
    }

    this.setData({ busy: true });

    iot.setMaxTarget(next).then(function () {
      self.setData({ busy: false });
      /* 先把用户点的值显示出来，不等设备回读 */
      self._pending = next;
      self._paint(next, self.data.targetText);
      wx.showToast({ title: '上限已下发', icon: 'none' });
      /* 再拉一次真实状态校准 */
      setTimeout(function () {
        self._load();
      }, CONFIRM_DELAY_MS);
    }).catch(function (err) {
      self.setData({ busy: false });
      self._pending = null;
      wx.showModal({
        title: '设置失败',
        content: (err && (err.message || err.code)) || '请求失败',
        showCancel: false
      });
    });
  },

  /**
   * 画上限的数值。
   *
   * @param {number|string} maxTarget 上限值
   * @param {number|string} target 当前目标温度
   */
  _paint: function (maxTarget, target) {
    this.setData({
      maxTargetText: maxTarget === null ? '--' : String(Math.round(Number(maxTarget))),
      targetText: target === null ? '--' : String(Math.round(Number(target))),
      /* 到上限就把「+」置灰，跟网页一致 */
      atLimit: maxTarget !== null && Number(maxTarget) >= props.TARGET_MAX_LIMIT
    });
  },

  /** 去「启用的温室」页 */
  onZones: function () {
    wx.navigateTo({ url: '/pages/zones/zones' });
  },

  /** 去「模式回差」页 */
  onHyst: function () {
    wx.navigateTo({ url: '/pages/hyst/hyst' });
  },

  /** 去「云端接入」页 */
  onCloud: function () {
    wx.navigateTo({ url: '/pages/cloud/cloud' });
  },

  /** 退出登录：清掉本机存的口令哈希，回到登录页 */
  onLogout: function () {
    wx.showModal({
      title: '退出登录？',
      content: '退出后需要重新输入设备管理密码才能继续使用。',
      confirmText: '退出登录',
      cancelText: '取消'
    }).then(function (res) {
      if (!res.confirm) {
        return;
      }
      auth.clear();
      wx.reLaunch({ url: '/pages/login/login' });
    }).catch(function () {
      /* 用户没弹出来就算了 */
    });
  },

  /** 去「继电器调试」页 */
  onDebug: function () {
    wx.navigateTo({ url: '/pages/debug/debug' });
  },

  /** 立即刷新 */
  onRefresh: function () {
    this._load();
  }
});
