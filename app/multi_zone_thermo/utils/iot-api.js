/**
 * 阿里云 IoT 物模型接口：读快照、下发属性。
 *
 * 读用 QueryDevicePropertyStatus（一次拿回全部属性快照）；
 * 写用 SetDeviceProperty（平台把设置值以 thing.property.set 下发给设备，
 * 固件收到后立即生效并回读上报）。
 */

'use strict';

var request = require('./aliyun-request.js');
var props = require('./props.js');
var config = require('../config/index.js');

/**
 * 拼上设备定位参数。
 *
 * @param {object} params 待补充的参数表
 * @returns {object} 补充后的参数表
 */
function withDevice(params) {
  params.ProductKey = config.productKey;
  params.DeviceName = config.deviceName;

  /* 公共实例有实例 ID 时必须传，没有就整条省掉 */
  if (config.iotInstanceId) {
    params.IotInstanceId = config.iotInstanceId;
  }

  return params;
}

/**
 * 读一次设备属性快照。
 *
 * @returns {Promise<object>} 解析后的内部状态
 */
function querySnapshot() {
  return request.request('QueryDevicePropertyStatus', withDevice({}))
    .then(props.parseSnapshot);
}

/**
 * 下发属性设置。
 *
 * @param {object} items 属性表，形如 { targetTemp: { v: 28, type: 'float' } }
 * @returns {Promise<object>} 阿里云响应体
 */
function setProperties(items) {
  return request.request('SetDeviceProperty', withDevice({
    Items: props.buildItems(items)
  }));
}

/**
 * 设置整机目标温度。
 *
 * @param {number} value 目标温度（℃）
 * @returns {Promise<object>} 阿里云响应体
 */
function setTarget(value) {
  return setProperties({ targetTemp: { v: value, type: 'float' } });
}

/**
 * 设置整机温控总开关。
 *
 * @param {boolean} on 是否开启
 * @returns {Promise<object>} 阿里云响应体
 */
function setPower(on) {
  return setProperties({ powerSwitch: { v: on, type: 'bool' } });
}

/**
 * 设置运行模式。
 *
 * @param {number} mode 0 自动 / 3 制热 / 5 节能
 * @returns {Promise<object>} 阿里云响应体
 */
function setMode(mode) {
  return setProperties({ mode: { v: mode, type: 'int' } });
}

/**
 * 设置目标温度上限。
 *
 * @param {number} value 上限（℃）
 * @returns {Promise<object>} 阿里云响应体
 */
function setMaxTarget(value) {
  return setProperties({ maxTarget: { v: value, type: 'float' } });
}

/**
 * 设置启用哪些温室。
 *
 * @param {number} mask 位掩码，bit0~bit5 对应通道 1~6
 * @returns {Promise<object>} 阿里云响应体
 */
function setEnabledMask(mask) {
  return setProperties({ enabledMask: { v: mask, type: 'int' } });
}

/**
 * 设置某个模式的回差。
 *
 * 回差 = 起始加热阈值相对目标温度的落后量，精度 0.1℃。
 *
 * @param {number} mode 0 自动 / 3 制热 / 5 节能
 * @param {number} value 回差（℃）
 * @returns {Promise<object>} 阿里云响应体
 */
function setHysteresis(mode, value) {
  var items = {};
  if (mode === 0) {
    items.hystAuto = { v: value, type: 'float' };
  } else if (mode === 3) {
    items.hystHeat = { v: value, type: 'float' };
  } else if (mode === 5) {
    items.hystEco = { v: value, type: 'float' };
  } else {
    return Promise.reject(new Error('不支持的模式：' + mode));
  }
  return setProperties(items);
}

/**
 * 设置某一路的手动接管状态。
 *
 * 固件收到后立即动作并回读上报，不写 NVS，设备重启后自动回到温控控制。
 * 未启用的温室会被固件静默忽略。
 *
 * @param {number} zone 通道号，1 开始
 * @param {number} state 0 交回自动 / 1 强制开 / 2 强制关
 * @returns {Promise<object>} 阿里云响应体
 */
function setManual(zone, state) {
  var items = {};
  items['manual' + zone] = { v: state, type: 'int' };
  return setProperties(items);
}

/**
 * 设置定时任务表。
 *
 * 固件收到后整表替换，不是追加 —— 每次都要把完整的表发过去。
 *
 * @param {object[]} tasks 定时任务列表
 * @returns {Promise<object>} 阿里云响应体
 */
function setSchedule(tasks) {
  return setProperties({
    schedule: { v: props.toScheduleArray(tasks), type: 'array' }
  });
}

module.exports = {
  querySnapshot: querySnapshot,
  setProperties: setProperties,
  setTarget: setTarget,
  setPower: setPower,
  setMode: setMode,
  setMaxTarget: setMaxTarget,
  setEnabledMask: setEnabledMask,
  setHysteresis: setHysteresis,
  setManual: setManual,
  setSchedule: setSchedule
};
