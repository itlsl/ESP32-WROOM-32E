/**
 * 主面板：实时数据 + 温室配置。
 *
 * 布局与固件网页的主面板一致，改动方式也一样：
 * 写操作走云端期望属性，设备收到后回读上报，本地延迟 1.5 秒再刷新，
 * 不在本地下发后立刻改显示值。
 *
 * WXML 里不支持比较运算，所有状态都在这里算好再 setData。
 */

'use strict';

var iot = require('../../utils/iot-api.js');
var props = require('../../utils/props.js');
var config = require('../../config/index.js');

/**
 * 下发后等设备回读上报的间隔（毫秒）。
 *
 * 设备每 5 秒上报一次，刷太快会读到还没更新的旧值、界面跳回去。
 */
var CONFIRM_DELAY_MS = 6000;

/** 可选的运行模式，与固件一致 */
var MODE_DEFS = [
  { v: 0, n: '自动', i: '◉' },
  { v: 3, n: '制热', i: '☀' },
  { v: 5, n: '节能', i: '◐' }
];

/**
 * 格式化当前时间。
 *
 * 不用 toLocaleString —— 部分机型的基础库不带完整 ICU，格式化结果不稳定。
 *
 * @returns {string} 形如 2026-10-31 21:05:07
 */
function nowText() {
  var d = new Date();

  function pad(n) {
    return n < 10 ? '0' + n : String(n);
  }

  return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate()) +
         ' ' + pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
}

Page({
  data: {
    tab: 'live',
    showLive: true,
    showConfig: false,
    configured: config.configured,
    online: false,
    errorMsg: '',
    stale: false,
    staleText: '',
    updatedAt: '',
    busy: false,
    target: null,
    maxTarget: null,
    targetText: '--',
    maxTargetText: '--',
    mode: null,
    modeText: '--',
    powerText: '--',
    stateText: '--',
    powerOn: false,
    zones: [],
    hasZones: false,
    modeList: MODE_DEFS.map(function (m) {
      return { v: m.v, n: m.n, i: m.i, on: false };
    })
  },

  _timer: null,
  _loading: false,

  onShow: function () {
    var self = this;

    this._stop();
    this._fetch();
    this._timer = setInterval(function () {
      self._fetch();
    }, config.pollIntervalMs);
  },

  onHide: function () {
    this._stop();
  },

  onUnload: function () {
    this._stop();
  },

  /** 停掉轮询定时器 */
  _stop: function () {
    if (this._timer) {
      clearInterval(this._timer);
      this._timer = null;
    }
  },

  /** 拉一次设备状态 */
  _fetch: function () {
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
      self.setData({
        online: false,
        errorMsg: (err && (err.message || err.code)) || '请求失败'
      });
    });
  },

  /** 把快照铺到界面上 */
  _apply: function (snap) {
    var rows = [];
    var anyHot = false;
    var i;

    for (i = 0; i < props.ZONE_COUNT; i++) {
      if (!((snap.enabledMask >> i) & 1)) {
        continue;
      }
      if (snap.heaters[i]) {
        anyHot = true;
      }
      rows.push({
        name: '温室' + (i + 1),
        temp: snap.temps[i] === null ? '--' : snap.temps[i].toFixed(0),
        hot: snap.heaters[i]
      });
    }

    var modeText = '自动';
    for (i = 0; i < MODE_DEFS.length; i++) {
      if (MODE_DEFS[i].v === snap.mode) {
        modeText = MODE_DEFS[i].n;
      }
    }

    /* 设备每 5 秒上报一次，超过 30 秒没更新基本就是掉线了 */
    var stale = false;
    var staleText = '';
    if (snap.updatedAt) {
      var age = Math.round((Date.now() - snap.updatedAt) / 1000);
      stale = age > 30;
      staleText = String(age);
    }

    this.setData({
      online: true,
      errorMsg: '',
      stale: stale,
      staleText: staleText,
      updatedAt: nowText(),
      zones: rows,
      hasZones: rows.length > 0,
      target: snap.target,
      maxTarget: snap.maxTarget,
      targetText: snap.target === null ? '--' : snap.target.toFixed(0),
      maxTargetText: snap.maxTarget === null ? '--' : snap.maxTarget.toFixed(0),
      mode: snap.mode,
      modeText: modeText,
      powerOn: snap.power,
      powerText: snap.power ? '已开启' : '已关闭',
      stateText: !snap.power ? '已关闭' : (anyHot ? '加热中' : '已达标'),
      modeList: MODE_DEFS.map(function (m) {
        return { v: m.v, n: m.n, i: m.i, on: m.v === snap.mode };
      })
    });
  },

  /**
   * 下发一个设置，并等设备回读后刷新。
   *
   * @param {Promise} promise 下发请求
   * @param {string} label 操作名，用于提示
   */
  _send: function (promise, label) {
    var self = this;

    /* 上一次设置还没回来就不接新的，避免连点把值叠加错 */
    if (this.data.busy) {
      return;
    }

    this.setData({ busy: true });

    promise.then(function () {
      self.setData({ busy: false });
      wx.showToast({ title: label + '已下发', icon: 'none' });
      setTimeout(function () {
        self._fetch();
      }, CONFIRM_DELAY_MS);
    }).catch(function (err) {
      self.setData({ busy: false });
      wx.showModal({
        title: label + '失败',
        content: ((err && (err.message || err.code)) || '请求失败') +
                 '\n\n设备不在线时设置不会生效，请确认设备已连上阿里云。',
        showCancel: false
      });
    });
  },

  /** 切换页签 */
  onTab: function (e) {
    var tab = e.currentTarget.dataset.tab;
    this.setData({
      tab: tab,
      showLive: tab === 'live',
      showConfig: tab === 'config'
    });
  },

  /** 右上角齿轮：进设置页，各功能入口都在设置页里列着 */
  onGear: function () {
    console.log('[index] 齿轮 → 设置页');
    wx.navigateTo({ url: '/pages/settings/settings' });
  },

  /** 去「启用的温室」页 */
  onZones: function () {
    wx.navigateTo({ url: '/pages/zones/zones' });
  },

  /** 手动刷新 */
  onRefresh: function () {
    this._fetch();
  },

  /** 目标温度加减 */
  onStep: function (e) {
    var delta = Number(e.currentTarget.dataset.delta);
    var target = this.data.target;
    var maxTarget = this.data.maxTarget;

    if (target === null || maxTarget === null) {
      return;
    }

    var next = Math.round(target) + delta;
    if (next < props.TARGET_MIN || next > maxTarget) {
      return;
    }

    this._send(iot.setTarget(next), '目标温度');
  },

  /** 整机温控总开关 */
  onPower: function () {
    this._send(iot.setPower(!this.data.powerOn), this.data.powerOn ? '关机' : '开机');
  },

  /** 切换运行模式 */
  onMode: function (e) {
    var mode = Number(e.currentTarget.dataset.mode);
    if (mode === this.data.mode) {
      return;
    }
    this._send(iot.setMode(mode), '模式');
  }
});
