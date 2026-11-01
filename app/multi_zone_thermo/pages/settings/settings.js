/**
 * 设置页：目标温度上限 + 各功能入口。
 *
 * 版式与固件网页的设置页一致：最高温度单独一行（− 值 + 同排），
 * 下面一张卡列出各功能入口。接入信息挪到「云端接入」子页。
 */

'use strict';

var iot = require('../../utils/iot-api.js');
var props = require('../../utils/props.js');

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
      self.setData({
        online: true,
        errorMsg: '',
        maxTargetText: snap.maxTarget === null ? '--' : snap.maxTarget.toFixed(0),
        targetText: snap.target === null ? '--' : snap.target.toFixed(0),
        /* 到上限就把「+」置灰，跟网页一致 */
        atLimit: snap.maxTarget !== null && snap.maxTarget >= props.TARGET_MAX_LIMIT
      });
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
      wx.showToast({ title: '上限已下发', icon: 'none' });
      /* 设备每 5 秒上报一次，等它报上来再刷新 */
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
    });
  },

  /** 去「启用的温室」页 */
  onZones: function () {
    wx.navigateTo({ url: '/pages/zones/zones' });
  },

  /** 去「云端接入」页 */
  onCloud: function () {
    wx.navigateTo({ url: '/pages/cloud/cloud' });
  },

  /** 立即刷新 */
  onRefresh: function () {
    this._load();
  }
});
