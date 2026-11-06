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
var auth = require('../../utils/auth.js');

/**
 * 下发后多久去拉一次快照校准（毫秒）。
 *
 * 实测：SetDeviceProperty 返回后约 600ms 云端快照就能读到新值 ——
 * 固件收到设置会立刻回读上报，平台也立刻入库，不必等 5 秒的上报周期。
 */
var CONFIRM_DELAY_MS = 1200;

/**
 * 乐观值的有效期（毫秒）。
 *
 * 设备如果拒绝了这个值（比如目标温度超过上限被夹紧），云端就永远
 * 追不上乐观值，这段时间过后放弃乐观值、让真实值接管。
 */
var PENDING_TTL_MS = 8000;

/**
 * 判定「设备拒绝了这个值」的宽限期（毫秒）。
 *
 * 下发到设备回读之间有延迟，这期间拉到的快照还是旧值 —— 这不是拒绝，
 * 不能据此撤掉乐观值（否则界面会闪回旧值又跳回来）。
 * 过了这个宽限还不同，才当作设备没接受。
 */
var PENDING_GRACE_MS = 2500;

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

  /** 最近一次云端快照，用于在乐观值之上重画界面 */
  _lastSnap: null,

  /** 待设备确认的乐观值，null 表示没有 */
  _pending: null,

  onShow: function () {
    var self = this;

    /* 用户可能刚在「云端接入」页填了 AccessKey，切回来要立刻反映出来 */
    this.setData({ configured: config.configured });

    this._stop();

    /* 没登录就什么都看不到：先用本机存的口令静默试一次，
       试不过才把人送去登录页。 */
    if (!auth.isAuthed()) {
      auth.trySilent().then(function (ok) {
        if (ok) {
          self._start();
        } else {
          /* 未登录就不留旧数据：刚才那一屏温度不算数了 */
          self.setData({ zones: [], hasZones: false, target: null, targetText: '--' });
          wx.redirectTo({ url: '/pages/login/login' });
        }
      });
      return;
    }

    this._start();
  },

  /** 开始轮询 */
  _start: function () {
    var self = this;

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

    /* 存一份原始快照：乐观更新时要在它之上重画界面 */
    this._lastSnap = snap;

    for (i = 0; i < props.ZONE_COUNT; i++) {
      if (!((snap.enabledMask >> i) & 1)) {
        continue;
      }
      if (snap.heaters[i]) {
        anyHot = true;
      }
      var hasTemp = snap.temps[i] !== null;
      rows.push({
        name: '温室' + (i + 1),
        temp: hasTemp ? snap.temps[i].toFixed(1) : '--',
        /* 没插传感器时没有温度值，单位也不显示，避免出现「--℃」 */
        hasTemp: hasTemp,
        hot: snap.heaters[i],
        /* 三种状态：传感器异常 / 加热中 / 已达标。
           没有读数时不能显示「已达标」—— 那是在告诉用户这路正常，
           实际是传感器没接上，属于误导。 */
        state: !hasTemp ? 'error' : (snap.heaters[i] ? 'hot' : 'ok')
      });
    }

    /* 乐观值覆盖：设备还没回读新值时，先把用户刚点的结果显示出来。
       覆盖只在预期窗口内有效，超时或设备回报了别的值就交回真实值。 */
    var view = this._overlay(snap);

    var modeText = '自动';
    for (i = 0; i < MODE_DEFS.length; i++) {
      if (MODE_DEFS[i].v === view.mode) {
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
      target: view.target,
      maxTarget: view.maxTarget,
      targetText: view.target === null ? '--' : view.target.toFixed(0),
      maxTargetText: view.maxTarget === null ? '--' : view.maxTarget.toFixed(0),
      mode: view.mode,
      modeText: modeText,
      powerOn: view.power,
      powerText: view.power ? '已开启' : '已关闭',
      stateText: !view.power ? '已关闭' : (anyHot ? '加热中' : '已达标'),
      modeList: MODE_DEFS.map(function (m) {
        return { v: m.v, n: m.n, i: m.i, on: m.v === view.mode };
      })
    });
  },

  /**
   * 把乐观值盖在快照上。
   *
   * 下发成功到设备回读上报之间有几百毫秒，这段时间里界面如果还显示旧值，
   * 用户会以为没点上。这里让界面立刻显示期望值，等真实值到了自然覆盖。
   *
   * @param {object} snap 云端快照
   * @returns {object} 用于显示的值
   */
  _overlay: function (snap) {
    var pending = this._pending;
    var view = {
      target: snap.target,
      maxTarget: snap.maxTarget,
      mode: snap.mode,
      power: snap.power
    };

    if (!pending) {
      return view;
    }

    var age = Date.now() - pending.at;

    /* 乐观值过期：设备始终没回应，放弃它 */
    if (age > PENDING_TTL_MS) {
      this._pending = null;
      return view;
    }

    /* 设备已经报回了相同的值，说明设置生效了，收掉乐观值 */
    var settled = (snap.target === pending.target) &&
                  (snap.mode === pending.mode) &&
                  (snap.power === pending.power);
    if (settled) {
      this._pending = null;
      return view;
    }

    /* 设备报回了别的值，但可能只是回读还没到（轮询和回读是两回事）。
       只有过了宽限期还不同，才判定设备拒绝了这次设置。 */
    if (age > PENDING_GRACE_MS) {
      this._pending = null;
      return view;
    }

    view.target = pending.target;
    view.maxTarget = pending.maxTarget;
    view.mode = pending.mode;
    view.power = pending.power;
    return view;
  },

  /**
   * 下发一个设置。
   *
   * 下发成功后立刻用乐观值刷新界面（用户马上能看到数字变了），
   * 再延迟一小会儿拉一次快照，用设备的真实回读把乐观值校准掉。
   *
   * @param {Promise} promise 下发请求
   * @param {string} label 操作名，用于提示
   * @param {object} optimistic 期望生效的值 { target, maxTarget, mode, power }
   */
  _send: function (promise, label, optimistic) {
    var self = this;

    /* 上一次设置还没回来就不接新的，避免连点把值叠加错 */
    if (this.data.busy) {
      return;
    }

    this.setData({ busy: true });

    promise.then(function () {
      self.setData({ busy: false });

      /* 先按用户点的值显示，不等设备回读 */
      self._pending = {
        at: Date.now(),
        target: optimistic.target,
        maxTarget: optimistic.maxTarget,
        mode: optimistic.mode,
        power: optimistic.power
      };
      if (self._lastSnap) {
        self._apply(self._lastSnap);
      }

      wx.showToast({ title: label + '已下发', icon: 'none' });

      /* 再拉一次真实状态校准。设备拒绝了这个值时，
         _overlay 里的比对会把乐观值撤掉，界面回到设备的真实值。 */
      setTimeout(function () {
        self._fetch();
      }, CONFIRM_DELAY_MS);
    }).catch(function (err) {
      self.setData({ busy: false });
      self._pending = null;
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

  /** 去「定时设置」页 */
  onTimer: function () {
    wx.navigateTo({ url: '/pages/timer/timer' });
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

    this._send(iot.setTarget(next), '目标温度', {
      target: next,
      maxTarget: this.data.maxTarget,
      mode: this.data.mode,
      power: this.data.powerOn
    });
  },

  /** 整机温控总开关 */
  onPower: function () {
    var next = !this.data.powerOn;
    this._send(iot.setPower(next), next ? '开机' : '关机', {
      target: this.data.target,
      maxTarget: this.data.maxTarget,
      mode: this.data.mode,
      power: next
    });
  },

  /** 切换运行模式 */
  onMode: function (e) {
    var mode = Number(e.currentTarget.dataset.mode);
    if (mode === this.data.mode) {
      return;
    }
    this._send(iot.setMode(mode), '模式', {
      target: this.data.target,
      maxTarget: this.data.maxTarget,
      mode: mode,
      power: this.data.powerOn
    });
  }
});
