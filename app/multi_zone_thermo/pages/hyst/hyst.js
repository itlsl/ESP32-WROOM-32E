/**
 * 「模式回差」页。
 *
 * 设置自动 / 制热 / 节能三个模式的回差：回差 = 起始加热阈值相对目标温度的落后量，
 * 目标 27℃、回差 1℃ 就是在低于 26℃ 时才加热，加热到 27℃ 断开。
 *
 * 与网页的 /hyst 页同款。写入走云端，有延迟，所以写完等一会儿再拉快照校准。
 */

'use strict';

var iot = require('../../utils/iot-api.js');
var props = require('../../utils/props.js');

/** 下发后多久拉一次快照校准（毫秒） */
var CONFIRM_DELAY_MS = 1200;

/** 三个可加热模式的说明文案 */
var DEFS = [
  { mode: 0, name: '自动模式', desc: '回差大一点更稳、更省电' },
  { mode: 3, name: '制热模式', desc: '回差小一点更贴近目标温度' },
  { mode: 5, name: '节能模式', desc: '回差越大越省电' }
];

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

  /**
   * 拉一次快照并铺成三行。
   */
  _load: function () {
    var self = this;

    if (this._loading) {
      return;
    }
    this._loading = true;

    iot.querySnapshot().then(function (snap) {
      self._loading = false;
      self._apply(snap);
    }).catch(function (err) {
      self._loading = false;
      self.setData({ errorMsg: (err && (err.message || err.code)) || '请求失败' });
    });
  },

  /**
   * 把快照里的回差铺成三行。
   *
   * @param {object} snap 设备属性快照
   */
  _apply: function (snap) {
    var hyst = snap.hyst || {};
    var rows = [];
    var i;

    for (i = 0; i < DEFS.length; i++) {
      var def = DEFS[i];
      var v = hyst[def.mode];

      rows.push({
        mode: def.mode,
        name: def.name,
        desc: def.desc,
        value: (typeof v === 'number' && isFinite(v)) ? v.toFixed(1) + '℃' : '--',
        /* 到边界就把对应按钮置灰 */
        minus: (typeof v === 'number') && v <= props.HYST_MIN,
        plus: (typeof v === 'number') && v >= props.HYST_MAX,
        /* 数值本身留着，算下一步用 */
        num: (typeof v === 'number' && isFinite(v)) ? v : NaN
      });
    }

    this.setData({ rows: rows, errorMsg: '' });
  },

  /**
   * 回差加减。
   *
   * 步进 0.1℃，范围 0 ~ 10℃。
   */
  onStep: function (e) {
    var self = this;

    var mode = Number(e.currentTarget.dataset.mode);
    var delta = Number(e.currentTarget.dataset.delta);

    if (this.data.busy) {
      return;
    }

    var row = null;
    var i;
    for (i = 0; i < this.data.rows.length; i++) {
      if (this.data.rows[i].mode === mode) {
        row = this.data.rows[i];
        break;
      }
    }
    if (!row || !isFinite(row.num)) {
      return;
    }

    var next = Math.round((row.num + delta) * 10) / 10;
    if (next < props.HYST_MIN) {
      next = props.HYST_MIN;
    }
    if (next > props.HYST_MAX) {
      next = props.HYST_MAX;
    }

    this.setData({ busy: true });

    iot.setHysteresis(mode, next).then(function () {
      self.setData({ busy: false });
      /* 设备回读后拉一次真实值校准 */
      setTimeout(function () {
        self._load();
      }, CONFIRM_DELAY_MS);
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
