/**
 * 云端接入页：只读展示小程序用的 AccessKey 与设备标识。
 *
 * 对应固件网页的「阿里云接入」页，但那里是往设备里写三元组，
 * 小程序这边是往云端读，所以只展示、不修改。密钥绝不显示。
 */

'use strict';

var config = require('../../config/index.js');

Page({
  data: {
    configured: false,
    rows: []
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
  }
});
