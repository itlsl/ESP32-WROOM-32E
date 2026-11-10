/**
 * 定时设置页。
 *
 * 与固件网页的 /timer 页同款：到点自动开关整机温控。
 * 固件侧是整表替换，所以每次增删改都是把完整的表重新下发一遍。
 */

'use strict';

var iot = require('../../utils/iot-api.js');

/** 下发后多久拉一次快照校准（毫秒） */
var CONFIRM_DELAY_MS = 1200;

/** 乐观值的有效期（毫秒）：设备没回读时先按用户点的显示 */
var PENDING_TTL_MS = 5000;

/** 设备能存的最大定时条数，与固件的 SCHED_MAX_TASKS 一致 */
var MAX_TASKS = 8;

/** 星期位掩码：bit0=周日 … bit6=周六，与固件的 scheduler 组件一致 */
var WEEKDAYS = [
  { n: '周一', b: 2 },
  { n: '周二', b: 4 },
  { n: '周三', b: 8 },
  { n: '周四', b: 16 },
  { n: '周五', b: 32 },
  { n: '周六', b: 64 },
  { n: '周日', b: 1 }
];

/** 每天都做 */
var DAILY = 127;

/**
 * 补零。
 *
 * @param {number} n 数值
 * @returns {string} 两位字符串
 */
function pad(n) {
  return n < 10 ? '0' + n : String(n);
}

/**
 * 把定时任务铺成界面用的行。
 *
 * @param {object[]} tasks 定时任务列表
 * @returns {object[]} 行数据
 */
function toRows(tasks) {
  return tasks.map(function (t, idx) {
    return {
      idx: idx,
      timeText: pad(t.hour) + ':' + pad(t.minute) + ':' + pad(t.second),
      actText: t.on ? '打开设备' : '关闭设备',
      actCls: t.on ? 'on' : 'off',
      daysText: daysText(t.days),
      enable: t.enable
    };
  });
}

/**
 * 把星期掩码转成文字。
 *
 * @param {number} days 星期掩码
 * @returns {string} 「每天」或「周一 周三」
 */
function daysText(days) {
  if (days === DAILY) {
    return '每天';
  }

  var names = [];
  for (var i = 0; i < WEEKDAYS.length; i++) {
    if (days & WEEKDAYS[i].b) {
      names.push(WEEKDAYS[i].n);
    }
  }
  return names.join(' ') || '（未选星期）';
}

Page({
  data: {
    rows: [],
    online: false,
    errorMsg: '',
    busy: false,

    /* 添加定时用的表单状态 */
    formOn: true,
    formDaily: true,
    formMask: 0,
    formHour: '07',
    formMinute: '30',
    formSecond: '00',
    /* 时间盒上的文字：空表示还没选过，显示引导文案 */
    timeText: '',
    /* 三列滚动选择器：时(0~23) / 分(0~59) / 秒(0~59) */
    timeRange: [[], [], []],
    timeSel: [7, 30, 0],
    weekSel: []
  },

  _loading: false,

  /** 云端返回的定时表（真实值） */
  _tasks: [],

  /** 待设备确认的定时表（乐观值），null 表示没有 */
  _pending: null,

  /** 乐观值的下发时刻 */
  _pendingAt: 0,

  /**
   * 当前显示的定时表：有待确认的乐观值时用乐观值。
   *
   * @returns {object[]} 定时任务列表
   */
  _current: function () {
    return this._pending !== null ? this._pending : this._tasks;
  },

  onLoad: function () {
    /* 构造时/分/秒三列的文本数组，multiSelector 用 */
    var hours = [];
    var i;
    for (i = 0; i < 24; i++) {
      hours.push(pad(i));
    }
    var mins = [];
    var secs = [];
    for (i = 0; i < 60; i++) {
      mins.push(pad(i));
      secs.push(pad(i));
    }
    this.setData({ timeRange: [hours, mins, secs], weekSel: this._weekSel(0) });
    this._resetTime();
  },

  onShow: function () {
    /* 每次进页面把时间选择器复位到当前时间，点开就是此刻 */
    this._resetTime();
    this._load();
  },

  /**
   * 把时间选择器复位到当前时间。
   *
   * 定时由设备时钟执行，但小程序端拿不到设备时间，用手机时间代替。
   * 复位后时间盒回到引导文案，表示「还没选过」。
   */
  _resetTime: function () {
    var d = new Date();
    var h = d.getHours();
    var m = d.getMinutes();
    var s = d.getSeconds();

    this.setData({
      timeSel: [h, m, s],
      formHour: pad(h),
      formMinute: pad(m),
      formSecond: pad(s),
      timeText: ''
    });
  },

  /** 拉一次定时表 */
  _load: function () {
    var self = this;

    if (this._loading) {
      return;
    }
    this._loading = true;

    iot.querySnapshot().then(function (snap) {
      self._loading = false;
      self._tasks = snap.schedule || [];

      /* 乐观值：设备还没回读时继续显示用户刚改的表 */
      var tasks = self._tasks;
      if (self._pending !== null) {
        if (Date.now() - self._pendingAt > PENDING_TTL_MS) {
          self._pending = null;
        } else {
          tasks = self._pending;
        }
      }

      self.setData({
        online: true,
        errorMsg: '',
        rows: toRows(tasks),
        phoneTime: nowText()
      });
    }).catch(function (err) {
      self._loading = false;
      self.setData({
        online: false,
        errorMsg: (err && (err.message || err.code)) || '请求失败'
      });
    });
  },

  /**
   * 下发整张定时表。
   *
   * @param {object[]} tasks 新的完整定时表
   * @param {string} label 操作名
   */
  _send: function (tasks, label) {
    var self = this;

    if (this.data.busy) {
      return;
    }

    this.setData({ busy: true });

    /* 先按用户点的结果显示，不等设备回读 */
    this._pending = tasks;
    this._pendingAt = Date.now();
    this.setData({ rows: toRows(tasks) });

    iot.setSchedule(tasks).then(function () {
      self.setData({ busy: false });
      wx.showToast({ title: label + '已下发', icon: 'none' });
      setTimeout(function () {
        self._load();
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
      self._load();
    });
  },

  /** 选定时内容：打开设备 / 关闭设备 */
  onContent: function (e) {
    this.setData({ formOn: e.currentTarget.dataset.v === '1' });
  },

  /** 选重复方式：每天 / 自定义 */
  onRepeat: function (e) {
    this.setData({ formDaily: e.currentTarget.dataset.mode === 'daily' });
  },

  /** 勾选一个星期（再点一次取消） */
  onWeekday: function (e) {
    var bit = Number(e.currentTarget.dataset.b);
    var mask = this.data.formMask ^ bit;
    this.setData({ formMask: mask, weekSel: this._weekSel(mask) });
  },

  /**
   * 算出星期按钮的选中状态。
   *
   * WXML 的表达式不支持位运算，选中状态只能在这里算好。
   *
   * @param {number} mask 星期掩码
   * @returns {object[]} 星期按钮数据
   */
  _weekSel: function (mask) {
    return WEEKDAYS.map(function (w) {
      return { n: w.n, b: w.b, on: !!(mask & w.b) };
    });
  },

  /**
   * 三列选择器某一列在滚动（未点确定）。
   *
   * multiSelector 不处理 columnchange 的话，滚第二列时第一列会视觉回跳，
   * 所以这里实时把当前列的索引写回 value。
   *
   * @param {object} e 列变化事件
   */
  onTimeCol: function (e) {
    var sel = this.data.timeSel.slice();
    sel[e.detail.column] = e.detail.value;
    this.setData({ timeSel: sel });
  },

  /**
   * 三列选择器点确定。
   *
   * @param {object} e change 事件，detail.value 是三列的索引数组
   */
  onTimePick: function (e) {
    var sel = e.detail.value;
    var range = this.data.timeRange;
    this.setData({
      timeSel: sel,
      formHour: range[0][sel[0]],
      formMinute: range[1][sel[1]],
      formSecond: range[2][sel[2]],
      timeText: range[0][sel[0]] + ':' + range[1][sel[1]] + ':' + range[2][sel[2]]
    });
  },

  /** 添加一条定时 */
  onAdd: function () {
    var days = this.data.formDaily ? DAILY : this.data.formMask;
    var list = this._current();

    if (!days) {
      wx.showToast({ title: '请至少选择一个星期', icon: 'none' });
      return;
    }

    if (list.length >= MAX_TASKS) {
      wx.showToast({ title: '最多 ' + MAX_TASKS + ' 条定时', icon: 'none' });
      return;
    }

    var task = {
      enable: true,
      hour: Number(this.data.formHour),
      minute: Number(this.data.formMinute),
      second: Number(this.data.formSecond),
      days: days,
      on: this.data.formOn
    };

    this._send(list.concat([task]), '添加');
  },

  /** 删除一条定时 */
  onDelete: function (e) {
    var idx = Number(e.currentTarget.dataset.idx);
    var tasks = this._current().slice();
    tasks.splice(idx, 1);
    this._send(tasks, '删除');
  },

  /** 启用 / 停用一条定时 */
  onEnable: function (e) {
    var idx = Number(e.currentTarget.dataset.idx);
    var tasks = this._current().slice();
    var t = tasks[idx];

    if (!t) {
      return;
    }

    tasks[idx] = {
      enable: !t.enable,
      hour: t.hour,
      minute: t.minute,
      second: t.second,
      days: t.days,
      on: t.on
    };

    this._send(tasks, '更新');
  },

  /** 立即刷新 */
  onRefresh: function () {
    this._load();
  }
});

/**
 * 当前时间文字。
 *
 * @returns {string} 形如 21:05:07
 */
function nowText() {
  var d = new Date();
  return pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
}
