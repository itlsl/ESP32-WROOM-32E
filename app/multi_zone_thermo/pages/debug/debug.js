/**
 * 「继电器调试」页。
 *
 * 与固件网页的 /debug 页同款：手动接管某一路的加热继电器，
 * 不看温度判定、模式和整机总开关。
 *
 * 两点与网页不同：
 *  - 写入走云端，有延迟，界面先乐观更新、设备回读后再校准；
 *  - 网页的「该温室未启用」是 HTTP 400，云端只能靠固件静默忽略，
 *    所以这里在界面上直接不给未启用的路按钮。
 */

'use strict';

var iot = require('../../utils/iot-api.js');
var props = require('../../utils/props.js');

/** 下发后多久拉一次快照校准（毫秒） */
var CONFIRM_DELAY_MS = 1200;

/** 轮询间隔（毫秒），与网页调试页的 3 秒同量级 */
var POLL_INTERVAL_MS = 3000;

Page({
  data: {
    rows: [],
    busy: false,
    /* 挡板没点掉之前不轮询、不允许操作继电器 */
    entered: false,
    errorMsg: ''
  },

  _loading: false,

  _timer: null,

  /**
   * 待设备确认的手动接管值，key 是通道下标，null 表示没有。
   */
  _pending: {},

  onShow: function () {
    /* 从别的页回来还停在挡板上时，不自动开始轮询 */
    if (this.data.entered) {
      this._start();
    }
  },

  onHide: function () {
    this._stop();
  },

  onUnload: function () {
    this._stop();
  },

  /**
   * 开始轮询。
   */
  _start: function () {
    this._stop();
    this._load();
    this._timer = setInterval(this._load.bind(this), POLL_INTERVAL_MS);
  },

  /**
   * 停掉轮询。
   */
  _stop: function () {
    if (this._timer) {
      clearInterval(this._timer);
      this._timer = null;
    }
  },

  /**
   * 拉一次快照并铺成 6 行。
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
   * 把快照铺成 6 行。
   *
   * @param {object} snap 设备属性快照
   */
  _apply: function (snap) {
    var rows = [];
    var pending = this._pending;
    var i;

    for (i = 0; i < props.ZONE_COUNT; i++) {
      /* 乐观值：设备还没回读时先按用户刚点的状态显示；
         设备报回同样的值就说明确认了，把乐观值收掉。 */
      var manual = snap.manuals[i];
      if (i in pending) {
        if (manual === pending[i]) {
          delete pending[i];
        } else {
          manual = pending[i];
        }
      }

      var heater = snap.heaters[i];

      /* 网页的判定：手动接管时看接管状态，否则看继电器实际吸合。
         两端保持一致，页面上「已开启/已关闭」的含义才不会打架。 */
      var on = (manual === props.MANUAL.ON) ||
               (manual === props.MANUAL.AUTO && heater);

      var tag = '';
      if (manual === props.MANUAL.ON) {
        tag = ' · 手动开';
      } else if (manual === props.MANUAL.OFF) {
        tag = ' · 手动关';
      }

      var temp = snap.temps[i];

      rows.push({
        idx: i,
        name: '温室' + (i + 1),
        en: !!(snap.enabledMask & (1 << i)),
        temp: (temp === null) ? '--' : temp.toFixed(0) + '℃',
        hot: !!heater,
        /* 状态文字按继电器实际吸合状态给，与网页逐字一致；
           按钮的开关态按接管状态算（两者在固件里永远同步）。 */
        state: (heater ? '继电器吸合' : '继电器断开') + tag,
        on: on
      });
    }

    this.setData({ rows: rows, errorMsg: '' });
  },

  /**
   * 点「确定」进入调试。
   *
   * 与网页一致：进调试前把整机温控总开关关掉，避免温控逻辑同时动继电器。
   */
  onEnter: function () {
    var self = this;

    this.setData({ busy: true });

    iot.querySnapshot().then(function (snap) {
      if (!snap.power) {
        return null;
      }
      return iot.setPower(false);
    }).then(function () {
      self.setData({ busy: false, entered: true });
      self._start();
    }).catch(function (err) {
      self.setData({ busy: false });
      wx.showModal({
        title: '进入失败',
        content: (err && (err.message || err.code)) || '请求失败',
        showCancel: false
      });
    });
  },

  /**
   * 点按钮切换某一路的继电器。
   *
   * 网页上是单 toggle：吸合 → 强制关，断开 → 强制开。
   */
  onToggle: function (e) {
    var self = this;
    var idx = Number(e.currentTarget.dataset.idx);
    var row = this.data.rows[idx];

    if (this.data.busy || !row || !row.en) {
      return;
    }

    var next = row.on ? props.MANUAL.OFF : props.MANUAL.ON;

    /* 乐观更新：先把界面切过去 */
    var rows = this.data.rows.slice();
    var patch = {};
    var key;
    for (key in row) {
      patch[key] = row[key];
    }
    patch.on = (next === props.MANUAL.ON);
    patch.state = (next === props.MANUAL.ON ? '继电器吸合' : '继电器断开') +
                  (next === props.MANUAL.ON ? ' · 手动开' : ' · 手动关');
    rows[idx] = patch;
    this.setData({ rows: rows, busy: true });
    this._pending[idx] = next;

    iot.setManual(idx + 1, next).then(function () {
      self.setData({ busy: false });
      /* 设备回读后拉一次真实状态校准 */
      setTimeout(function () {
        self._load();
      }, CONFIRM_DELAY_MS);
    }).catch(function (err) {
      self.setData({ busy: false });
      delete self._pending[idx];
      wx.showModal({
        title: '设置失败',
        content: (err && (err.message || err.code)) || '请求失败',
        showCancel: false
      });
      self._load();
    });
  }
});
