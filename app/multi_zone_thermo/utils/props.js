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
  ENABLED_MASK: 'enabledMask'
};

/** 各路属性 identifier 的前缀，通道号从 1 开始 */
var PROP_TEMP = 'temp';
var PROP_HEATER = 'heater';

/** 固件接受的目标温度区间 */
var TARGET_MIN = -10;
var TARGET_MAX_LIMIT = 100;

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

  for (i = 0; i < ZONE_COUNT; i++) {
    /* 固件在读数无效时整条不上报，快照里就没有这个属性 —— 视为无效 */
    var temp = map[PROP_TEMP + (i + 1)];
    temps.push(typeof temp === 'number' && isFinite(temp) ? temp : null);
    heaters.push(map[PROP_HEATER + (i + 1)] === true);
  }

  return {
    temps: temps,
    heaters: heaters,
    target: typeof map[PROP.TARGET] === 'number' ? map[PROP.TARGET] : null,
    maxTarget: typeof map[PROP.MAX_TARGET] === 'number' ? map[PROP.MAX_TARGET] : null,
    mode: typeof map[PROP.MODE] === 'number' ? map[PROP.MODE] : null,
    power: map[PROP.POWER] === true,
    enabledMask: typeof map[PROP.ENABLED_MASK] === 'number' ? map[PROP.ENABLED_MASK] : 0,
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

module.exports = {
  ZONE_COUNT: ZONE_COUNT,
  PROP: PROP,
  TARGET_MIN: TARGET_MIN,
  TARGET_MAX_LIMIT: TARGET_MAX_LIMIT,
  parseSnapshot: parseSnapshot,
  buildItems: buildItems,
  buildMask: buildMask
};
