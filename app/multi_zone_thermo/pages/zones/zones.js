/**
 * 「启用的温室」页。
 *
 * 与固件网页的 /zones 页一样：点一下立即生效，没有保存按钮。
 * 未启用的路完全不参与温控 —— 固件会把该路继电器强制断开。
 */

'use strict';

var iot = require('../../utils/iot-api.js');
var props = require('../../utils/props.js');

Page({
  data: {
    rows: [],
    busy: false,
    errorMsg: ''
  },

  _loading: false,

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

    /* 先把界面切过去，云端确认后再刷新 */
    this.setData({ rows: rows, busy: true });

    iot.setEnabledMask(mask).then(function () {
      self.setData({ busy: false });
      wx.showToast({ title: '已更新', icon: 'none' });
      /* 设备每 5 秒上报一次，等它报上来再刷新，否则会读到旧值翻回去 */
      setTimeout(function () {
        self._load();
      }, 6000);
    }).catch(function (err) {
      self.setData({ busy: false });
      wx.showModal({
        title: '设置失败',
        content: (err && (err.message || err.code)) || '请求失败',
        showCancel: false
      });
      self._load();
    });
  }
});
