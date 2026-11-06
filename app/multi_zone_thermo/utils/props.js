/**
 * 物模型属性的常量、解析与下发拼装。
 *
 * 属性 identifier 与固件侧一一对应，见
 * multi_zone_thermo/components/aliyun_thing/aliyun_thing.c
 */

'use strict';

/** 加热路数，与固件的 ZONE_CTRL_COUNT 一致 */
var ZONE_COUNT = 6;

/** 整机属性 identifier */
var PROP = {
  TARGET: 'targetTemp',
  POWER: 'powerSwitch',
  MODE: 'mode',
  MAX_TARGET: 'maxTarget',
  ENABLED_MASK: 'enabledMask',
  HYST_AUTO: 'hystAuto',
  HYST_HEAT: 'hystHeat',
  HYST_ECO: 'hystEco',
  SCHEDULE: 'schedule',
  AUTH_PWD: 'authPwd',
  AUTH_OK: 'authOk',
  AUTH_SEQ: 'authSeq'
};

/** 各模式回差（℃）的默认值与可调区间，与固件一致 */
var HYST_MIN = 0;
var HYST_MAX = 10;
var HYST_STEP = 0.1;
var HYST_DEFAULT_AUTO = 1.0;
var HYST_DEFAULT_HEAT = 0.5;
var HYST_DEFAULT_ECO = 2.0;

/** 各路属性 identifier 的前缀，通道号从 1 开始 */
var PROP_TEMP = 'temp';
var PROP_HEATER = 'heater';
var PROP_MANUAL = 'manual';

/** 手动接管状态，与固件的 zone_manual_t 一致 */
var MANUAL = {
  AUTO: 0,   /**< 跟随温控逻辑 */
  ON: 1,     /**< 强制吸合加热 */
  OFF: 2     /**< 强制断开 */
};

/** 固件接受的目标温度区间 */
var TARGET_MIN = -10;
var TARGET_MAX_LIMIT = 100;

/** 无效温度的判定门槛（℃），与固件的 ZONE_TEMP_INVALID 一致。
    传感器没插时固件上报 -99 哨兵值，这个门槛以下的都当没有读数。 */
var TEMP_INVALID_C = -50;

/**
 * 按物模型类型把快照里的原始值转成 JS 值。
 *
 * 阿里云返回的 Value 可能是字符串，也可能是原生数字或布尔值。
 *
 * @param {*} value 原始值
 * @param {string} dataType 物模型类型
 * @returns {*} 转换后的值
 */
function coerce(value, dataType) {
  if (value === null || value === undefined) {
    return null;
  }

  switch (dataType) {
    case 'int':
    case 'float':
    case 'double':
      return Number(value);
    case 'bool':
      return value === true || value === 1 || value === '1' || value === 'true';
    case 'array':
    case 'struct':
      if (typeof value === 'string') {
        try {
          return JSON.parse(value);
        } catch (e) {
          return null;
        }
      }
      return value;
    default:
      return String(value);
  }
}

/**
 * 从 QueryDevicePropertyStatus 的响应里取出属性数组。
 *
 * 文档给的形状是 Data.List.PropertyStatusInfo[]，但 List 也可能直接是数组。
 *
 * @param {object} body 响应体
 * @returns {object[]} 属性数组，取不到时返回空数组
 */
function extractList(body) {
  var data = body && body.Data;
  if (!data || !data.List) {
    return [];
  }
  if (Array.isArray(data.List)) {
    return data.List;
  }
  if (Array.isArray(data.List.PropertyStatusInfo)) {
    return data.List.PropertyStatusInfo;
  }
  return [];
}

/**
 * 解析云端返回的定时表。
 *
 * 平台把数组属性当字符串回传，coerce 已经解析过一次，这里只做字段归一。
 *
 * @param {*} raw 原始数组
 * @returns {object[]} 定时任务列表
 */
function parseSchedule(raw) {
  if (!Array.isArray(raw)) {
    return [];
  }

  var out = [];
  var i;

  for (i = 0; i < raw.length; i++) {
    var t = raw[i] || {};
    out.push({
      enable: t.enable === true || t.enable === 1 || t.enable === '1' || t.enable === 'true',
      hour: Number(t.hour) || 0,
      minute: Number(t.minute) || 0,
      second: Number(t.second) || 0,
      days: Number(t.days) || 0,
      on: t.on === true || t.on === 1 || t.on === '1' || t.on === 'true'
    });
  }

  return out;
}

/**
 * 把属性快照解析成小程序内部状态。
 *
 * @param {object} body QueryDevicePropertyStatus 的响应体
 * @returns {object} 内部状态
 */
function parseSnapshot(body) {
  var list = extractList(body);
  var map = {};
  var newest = 0;
  var i;

  for (i = 0; i < list.length; i++) {
    var item = list[i];
    if (!item || !item.Identifier) {
      continue;
    }
    map[item.Identifier] = coerce(item.Value, item.DataType);

    /* 属性快照带上报时间，取最新的那个用来判断设备是不是掉线了 */
    var time = Number(item.Time);
    if (isFinite(time) && time > newest) {
      newest = time;
    }
  }

  var temps = [];
  var heaters = [];
  var manuals = [];

  for (i = 0; i < ZONE_COUNT; i++) {
    /* 传感器没插时固件上报 -99 哨兵值，属性缺失或低于门槛都当没有读数，
       界面显示 '--'。 */
    var temp = map[PROP_TEMP + (i + 1)];
    var valid = typeof temp === 'number' && isFinite(temp) && temp > TEMP_INVALID_C;
    temps.push(valid ? temp : null);
    heaters.push(map[PROP_HEATER + (i + 1)] === true);

    /* 手动接管状态，缺失就是自动 */
    var manual = map[PROP_MANUAL + (i + 1)];
    manuals.push(typeof manual === 'number' ? manual : MANUAL.AUTO);
  }

  return {
    temps: temps,
    heaters: heaters,
    manuals: manuals,
    target: typeof map[PROP.TARGET] === 'number' ? map[PROP.TARGET] : null,
    maxTarget: typeof map[PROP.MAX_TARGET] === 'number' ? map[PROP.MAX_TARGET] : null,
    mode: typeof map[PROP.MODE] === 'number' ? map[PROP.MODE] : null,
    power: map[PROP.POWER] === true,
    enabledMask: typeof map[PROP.ENABLED_MASK] === 'number' ? map[PROP.ENABLED_MASK] : 0,
    /* 各模式回差：属性缺失（设备是旧固件或云端还没发布该属性）就用默认值 */
    hyst: {
      0: typeof map[PROP.HYST_AUTO] === 'number' ? map[PROP.HYST_AUTO] : HYST_DEFAULT_AUTO,
      3: typeof map[PROP.HYST_HEAT] === 'number' ? map[PROP.HYST_HEAT] : HYST_DEFAULT_HEAT,
      5: typeof map[PROP.HYST_ECO] === 'number' ? map[PROP.HYST_ECO] : HYST_DEFAULT_ECO
    },
    /* 定时任务列表，空数组表示没有 */
    schedule: parseSchedule(map[PROP.SCHEDULE]),
    /* 设备是否已通过云端认证。设备重启后这个值会变回 false，
       小程序据此知道要重新认证。属性缺失（云端物模型还没发布 authOk）
       一律当未认证 —— 那时门禁也没启用，不影响使用。 */
    authOk: map[PROP.AUTH_OK] === true,
    /* 设备的云端认证尝试序号。每次认证尝试（成功或失败）都加一，
       只是个诊断用的计数器。 */
    authSeq: typeof map[PROP.AUTH_SEQ] === 'number' ? map[PROP.AUTH_SEQ] : 0,
    /* 设备回读的认证结果，形如 "<小程序这次尝试的随机串>:ok"。
       小程序靠随机串认领「这次的结果」——
       只看 authOk 会读到上一次尝试留在云端的旧值。 */
    authPwd: typeof map[PROP.AUTH_PWD] === 'string' ? map[PROP.AUTH_PWD] : '',
    /* 设备最后一次上报的时间（毫秒时间戳），0 表示没有 */
    updatedAt: newest
  };
}

/**
 * 把浮点数写成阿里云要求的 JSON 数字文本（至少带一位小数）。
 *
 * JSON.stringify(28) 得到的是 "28"，阿里云对 float/double 属性会拒收。
 *
 * @param {number} value 数值
 * @returns {string} JSON 数字文本
 */
function floatText(value) {
  var text = String(Number(Number(value).toFixed(2)));
  if (text.indexOf('.') === -1) {
    text += '.0';
  }
  return text;
}

/**
 * 拼出 SetDeviceProperty 的 Items 参数（JSON 对象字符串）。
 *
 * @param {object} items 属性表，形如 { targetTemp: { v: 28, type: 'float' } }
 * @returns {string} JSON 文本
 */
function buildItems(items) {
  var parts = [];

  Object.keys(items).forEach(function (key) {
    var item = items[key];
    var text;

    if (item.type === 'float') {
      text = floatText(item.v);
    } else if (item.type === 'bool') {
      text = item.v ? '1' : '0';
    } else if (item.type === 'array') {
      text = JSON.stringify(item.v);
    } else if (item.type === 'text') {
      /* 字符串必须带引号，否则拼出来的不是合法 JSON，平台直接拒收 */
      text = JSON.stringify(String(item.v));
    } else {
      text = String(item.v);
    }

    parts.push(JSON.stringify(key) + ':' + text);
  });

  return '{' + parts.join(',') + '}';
}

/**
 * 算出启用掩码：第 i 路（1 开始）勾选则置对应位。
 *
 * @param {boolean[]} enabled 6 路各自的启用状态
 * @returns {number} 位掩码
 */
function buildMask(enabled) {
  var mask = 0;
  var i;

  for (i = 0; i < ZONE_COUNT; i++) {
    if (enabled[i]) {
      mask |= 1 << i;
    }
  }
  return mask;
}

/**
 * 把定时任务列表转成云端要的数组结构。
 *
 * 数组里的 enable / on 是 bool，但阿里云物模型里 bool 底层是 int32，
 * 写 true/false 会被平台过滤掉，必须写成 0/1。
 *
 * @param {object[]} tasks 定时任务列表
 * @returns {object[]} 云端要的数组
 */
function toScheduleArray(tasks) {
  return tasks.map(function (t) {
    return {
      enable: t.enable ? 1 : 0,
      hour: t.hour,
      minute: t.minute,
      second: t.second,
      days: t.days,
      on: t.on ? 1 : 0
    };
  });
}

module.exports = {
  ZONE_COUNT: ZONE_COUNT,
  PROP: PROP,
  MANUAL: MANUAL,
  TARGET_MIN: TARGET_MIN,
  TARGET_MAX_LIMIT: TARGET_MAX_LIMIT,
  HYST_MIN: HYST_MIN,
  HYST_MAX: HYST_MAX,
  HYST_STEP: HYST_STEP,
  HYST_DEFAULT_AUTO: HYST_DEFAULT_AUTO,
  HYST_DEFAULT_HEAT: HYST_DEFAULT_HEAT,
  HYST_DEFAULT_ECO: HYST_DEFAULT_ECO,
  parseSnapshot: parseSnapshot,
  parseSchedule: parseSchedule,
  buildItems: buildItems,
  buildMask: buildMask,
  toScheduleArray: toScheduleArray
};
