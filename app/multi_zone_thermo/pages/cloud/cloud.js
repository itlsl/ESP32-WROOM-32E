/**
 * 云端接入页：管理小程序用的 AccessKey，并展示设备标识。
 *
 * 对应固件网页的「阿里云接入」页，但那里是往设备里写三元组，
 * 小程序这边是往云端读。密钥只存在本机沙箱（wx.storage）里，
 * 不落文件、不进小程序包、不上传到任何服务器。
 */

'use strict';

var config = require('../../config/index.js');

Page({
  data: {
    configured: false,
    rows: [],
    akId: '',
    akSecret: '',
    tip: '',
    tipKind: ''
  },

  onShow: function () {
    this._build();
  },

  /** 展示接入信息（AccessKeySecret 不显示） */
  _build: function () {
    var ak = config.accessKeyId || '';
    var masked = ak.length > 6 ? ak.slice(0, 4) + '****' + ak.slice(-2) : '未配置';

    this.setData({
      configured: config.configured,
      rows: [
        { k: 'AccessKeyId', v: masked },
        { k: 'ProductKey（产品标识）', v: config.productKey },
        { k: 'DeviceName（设备名）', v: config.deviceName },
        { k: '实例 ID', v: config.iotInstanceId || '（未设置）' },
        { k: '地域', v: config.regionId },
        { k: '接口域名', v: config.endpoint },
        { k: '轮询间隔', v: (config.pollIntervalMs / 1000) + ' 秒' }
      ]
    });
  },

  onAkId: function (e) {
    this.setData({ akId: e.detail.value });
  },

  onAkSecret: function (e) {
    this.setData({ akSecret: e.detail.value });
  },

  /** 保存到本机沙箱 */
  saveAk: function () {
    var id = (this.data.akId || '').trim();
    var secret = (this.data.akSecret || '').trim();

    if (!id || !secret) {
      this.setData({ tip: '两个都要填', tipKind: 'err' });
      return;
    }

    config.setAccessKey(id, secret);

    /* 不回显密钥，只清掉输入框 */
    this.setData({ akId: '', akSecret: '', tip: '已保存到本机', tipKind: 'ok' });
    this._build();
  },

  /** 清除本机沙箱里的 AccessKey */
  clearAk: function () {
    config.clearAccessKey();
    this.setData({ akId: '', akSecret: '', tip: '已清除', tipKind: 'ok' });
    this._build();
  }
});
