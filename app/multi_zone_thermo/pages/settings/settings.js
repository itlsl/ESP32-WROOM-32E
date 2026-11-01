/**
 * 设置页：目标温度上限、云端接入信息。
 *
 * 接入信息只读展示（AccessKeySecret 不上屏）。
 */

'use strict';

var iot = require('../../utils/iot-api.js');
var props = require('../../utils/props.js');
var config = require('../../config/index.js');

Page({
  data: {
    maxTargetText: '--',
    targetText: '--',
    online: false,
    errorMsg: '',
    info: []
  },

  _loading: false,

  onShow: function () {
    this._load();
    this._buildInfo();
  },

  /** 展示云端接入信息（密钥不显示） */
  _buildInfo: function () {
    var ak = config.accessKeyId || '';
    var masked = ak.length > 6 ? ak.slice(0, 4) + '****' + ak.slice(-2) : '未配置';

    this.setData({
      info: [
        { k: 'AccessKeyId', v: masked },
        { k: 'ProductKey', v: config.productKey },
        { k: 'DeviceName', v: config.deviceName },
        { k: '实例 ID', v: config.iotInstanceId || '（未设置）' },
        { k: '地域', v: config.regionId },
        { k: '接口域名', v: config.endpoint },
        { k: '轮询间隔', v: (config.pollIntervalMs / 1000) + ' 秒' }
      ]
    });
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
        targetText: snap.target === null ? '--' : snap.target.toFixed(0)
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

    if (!isFinite(current) || this.data.maxTargetText === '--') {
      return;
    }

    var next = current + delta;
    if (next < 0 || next > props.TARGET_MAX_LIMIT) {
      return;
    }

    iot.setMaxTarget(next).then(function () {
      wx.showToast({ title: '上限已下发', icon: 'none' });
      /* 设备每 5 秒上报一次，等它报上来再刷新 */
      setTimeout(function () {
        self._load();
      }, 6000);
    }).catch(function (err) {
      wx.showModal({
        title: '设置失败',
        content: (err && (err.message || err.code)) || '请求失败',
        showCancel: false
      });
    });
  },

  /** 立即刷新 */
  onRefresh: function () {
    this._load();
  }
});
