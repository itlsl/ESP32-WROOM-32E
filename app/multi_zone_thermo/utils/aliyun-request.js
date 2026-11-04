/**
 * 阿里云 OpenAPI 的请求封装：拼签名 URL、发请求、统一错误处理。
 *
 * 所有对外请求都从这里出去，日后要改成走自己的代理，只需改这一处。
 */

'use strict';

var sign = require('./aliyun-sign.js');
var config = require('../config/index.js');

/** 与阿里云服务器的时间差（毫秒）。手机时钟不准时用服务器时间校正 */
var serverTimeOffset = 0;

/**
 * 用微信服务器的时间校正本地时钟。
 *
 * 阿里云对 Timestamp 有时间窗限制，手机时钟不准会直接签名失败。
 *
 * @returns {Promise<void>} 校正完成
 */
function syncServerTime() {
  return new Promise(function (resolve) {
    if (!wx.getNetworkTime) {
      resolve();
      return;
    }

    wx.getNetworkTime({
      success: function (res) {
        serverTimeOffset = res.time - Date.now();
        resolve();
      },
      fail: function () {
        resolve();
      }
    });
  });
}

/**
 * 取当前时间（含服务器时间校正）。
 *
 * @returns {number} Unix 毫秒时间戳
 */
function now() {
  return Date.now() + serverTimeOffset;
}

/**
 * 把响应体解析成对象。
 *
 * @param {*} data wx.request 给的响应体
 * @returns {object|null} 解析结果，失败返回 null
 */
function parseBody(data) {
  if (data && typeof data === 'object') {
    return data;
  }
  if (typeof data === 'string') {
    try {
      return JSON.parse(data);
    } catch (e) {
      return null;
    }
  }
  return null;
}

/**
 * 平台只给 Code 不给说明时，把常见错误翻成人话。
 *
 * 阿里云不少错误的 ErrorMessage 是空字符串，光看「请求失败」没法定位。
 *
 * @param {string} code 平台返回的错误码
 * @returns {string} 能照着做的提示
 */
function explainCode(code) {
  if (!code) {
    return '请求失败';
  }
  if (code.indexOf('QueryPropertyNotFound') >= 0) {
    return '云端物模型里没有这个属性，请在控制台导入并发布 cloud/tsl.json';
  }
  if (code.indexOf('SignatureDoesNotMatch') >= 0) {
    return '签名不匹配，请检查 AccessKey 和密钥';
  }
  if (code.indexOf('Forbidden') >= 0) {
    return 'RAM 用户没有这个接口的权限';
  }
  return '请求失败（' + code + '）';
}

/**
 * 调用一个阿里云 IoT OpenAPI。
 *
 * @param {string} action 接口名，如 QueryDevicePropertyStatus
 * @param {object} params 接口自定义参数
 * @returns {Promise<object>} 解析后的响应体
 */
function request(action, params) {
  /* 没填密钥就别发请求了，直接给出能照着做的提示 */
  if (!config.configured) {
    return Promise.reject({
      code: 'NOT_CONFIGURED',
      message: '未配置 AccessKey，请先创建 config/secret.js'
    });
  }

  var all = sign.commonParams({
    accessKeyId: config.accessKeyId,
    regionId: config.regionId,
    serverTimeMs: now()
  });

  Object.keys(params || {}).forEach(function (key) {
    all[key] = params[key];
  });
  all.Action = action;

  var signed = sign.sign(all, config.accessKeySecret, 'POST');
  var url = 'https://' + config.endpoint + '/?' + signed.canonicalQueryString +
            '&Signature=' + sign.quoteValue(signed.signature);

  return new Promise(function (resolve, reject) {
    wx.request({
      url: url,
      method: 'POST',
      timeout: config.requestTimeoutMs,
      success: function (res) {
        var body = parseBody(res.data);

        if (!body) {
          reject({
            code: 'BAD_RESPONSE',
            message: '服务器返回的不是 JSON（HTTP ' + res.statusCode + '）',
            statusCode: res.statusCode
          });
          return;
        }

        /* 阿里云的错误是 HTTP 4xx + JSON，字段叫 Code / ErrorMessage */
        if (res.statusCode !== 200 || body.Success === false || body.Code) {
          reject({
            code: body.Code || ('HTTP_' + res.statusCode),
            /* ErrorMessage 常常是空串，这时把 Code 翻成人话，别只丢「请求失败」 */
            message: body.ErrorMessage || body.Message || explainCode(body.Code),
            requestId: body.RequestId,
            statusCode: res.statusCode
          });
          return;
        }

        resolve(body);
      },
      fail: function (err) {
        reject({
          code: 'NETWORK',
          message: (err && err.errMsg) || '网络请求失败'
        });
      }
    });
  });
}

module.exports = {
  request: request,
  syncServerTime: syncServerTime,
  now: now
};
