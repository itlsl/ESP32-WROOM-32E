/**
 * 「启用的温室」页。
 *
 * 与固件网页的 /zones 页一样：点一下立即生效，没有保存按钮。
 * 未启用的路完全不参与温控 —— 固件会把该路继电器强制断开。
 */

'use strict';

var iot = require('../../utils/iot-api.js');
var props = require('../../utils/props.js');

/**
 * 下发后多久拉一次快照校准（毫秒）。
 *
 * 实测云端约 600ms 就能读到设备回读的新值，不必等 5 秒的上报周期。
 */
var CONFIRM_DELAY_MS = 1200;

Page({
  data: {
    rows: [],
    busy: false,
    errorMsg: ''
  },

  _loading: false,

  /** 待设备确认的启用掩码，null 表示没有 */
  _pendingMask: null,

  onShow: function () {
    this._load();
  },

  /** 拉一次快照并铺成 6 行 */
  _load: function () {
    var self = this;

    if (this._loading) {
      return;
    }
    this._loading = true;

    iot.querySnapshot().then(function (snap) {
      self._loading = false;
      self._apply(snap.enabledMask);
    }).catch(function (err) {
      self._loading = false;
      self.setData({ errorMsg: (err && (err.message || err.code)) || '请求失败' });
    });
  },

  /**
   * 把启用掩码铺成 6 行。
   *
   * @param {number} mask 位掩码
   */
  _apply: function (mask) {
    var rows = [];
    var i;

    /* 乐观值：设备还没回读时继续显示用户刚点的状态，
       设备报回真实掩码后自动收掉。 */
    if (this._pendingMask !== null && mask !== this._pendingMask) {
      this._pendingMask = null;
    }
    if (this._pendingMask !== null) {
      mask = this._pendingMask;
    }

    for (i = 0; i < props.ZONE_COUNT; i++) {
      rows.push({
        idx: i,
        name: '温室' + (i + 1),
        en: !!(mask & (1 << i))
      });
    }

    this.setData({ rows: rows, errorMsg: '' });
  },

  /** 点一下切换某一路的启用状态 */
  onToggle: function (e) {
    var self = this;
    var idx = Number(e.currentTarget.dataset.idx);
    var rows = this.data.rows.slice();
    var enabled = [];
    var i;

    rows[idx].en = !rows[idx].en;

    for (i = 0; i < rows.length; i++) {
      enabled.push(rows[i].en);
    }

    var mask = props.buildMask(enabled);

    /* 先把界面切过去，用户马上看到反馈 */
    this.setData({ rows: rows, busy: true });
    this._pendingMask = mask;

    iot.setEnabledMask(mask).then(function () {
      self.setData({ busy: false });
      wx.showToast({ title: '已更新', icon: 'none' });
      /* 设备回读后拉一次真实状态校准 */
      setTimeout(function () {
        self._load();
      }, CONFIRM_DELAY_MS);
    }).catch(function (err) {
      self.setData({ busy: false });
      self._pendingMask = null;
      wx.showModal({
        title: '设置失败',
        content: (err && (err.message || err.code)) || '请求失败',
        showCancel: false
      });
      self._load();
    });
  }
});
