/**
 * 阿里云 RPC 风格接口的签名。
 *
 * 规则逐条对照官方 SDK（aliyun-python-sdk-core 的 rpc_signature_composer.py
 * 与 sha_hmac1.py）实现，与官方对同一组参数算出的签名完全一致。
 */

'use strict';

var crypto = require('./sha1.js');

/**
 * 单个值的百分号编码，等价于 Python 的 urllib.parse.quote_plus。
 *
 * 保留 A-Za-z0-9-_.~，其余转大写 %XX；空格编成 %20（不是 +）。
 *
 * @param {*} value 待编码的值
 * @returns {string} 编码结果
 */
function quoteValue(value) {
  return encodeURIComponent(String(value))
    .replace(/!/g, '%21')
    .replace(/'/g, '%27')
    .replace(/\(/g, '%28')
    .replace(/\)/g, '%29')
    .replace(/\*/g, '%2A');
}

/**
 * 规范串整体的百分号编码，等价于 Python 的 urllib.parse.quote(safe='/')。
 *
 * 输入是已经编码过一遍的规范串，里面不会出现裸的 '/'，所以与 quoteValue
 * 的差别只体现在 '/' 上，这里保持一致即可。
 *
 * @param {*} value 待编码的值
 * @returns {string} 编码结果
 */
function quotePath(value) {
  return encodeURIComponent(String(value))
    .replace(/!/g, '%21')
    .replace(/'/g, '%27')
    .replace(/\(/g, '%28')
    .replace(/\)/g, '%29')
    .replace(/\*/g, '%2A');
}

/**
 * 计算接口签名。
 *
 * @param {object} params 参与签名的全部参数（不含 Signature）
 * @param {string} secret AccessKeySecret
 * @param {string} method HTTP 方法，'GET' 或 'POST'
 * @returns {{canonicalQueryString: string, stringToSign: string, signature: string}}
 *          signature 是未做 URL 编码的原始 Base64
 */
function sign(params, secret, method) {
  var keys = Object.keys(params).filter(function (key) {
    return params[key] !== undefined && params[key] !== null;
  }).sort();

  var canonicalQueryString = keys.map(function (key) {
    return quoteValue(key) + '=' + quoteValue(params[key]);
  }).join('&');

  var stringToSign = method + '&%2F&' + quotePath(canonicalQueryString);

  /* 官方 SDK 用 secret + '&' 作为 HMAC 密钥，别漏掉这个 '&' */
  var signature = crypto.base64(
    crypto.hmacSha1(crypto.utf8Bytes(secret + '&'), crypto.utf8Bytes(stringToSign))
  );

  return {
    canonicalQueryString: canonicalQueryString,
    stringToSign: stringToSign,
    signature: signature
  };
}

/**
 * 生成 ISO8601 的 UTC 时间戳（不带毫秒）。
 *
 * @param {number} ms Unix 毫秒时间戳
 * @returns {string} 形如 2026-10-31T12:00:00Z
 */
function isoTimestamp(ms) {
  var d = new Date(ms);

  function pad(n) {
    return n < 10 ? '0' + n : String(n);
  }

  return d.getUTCFullYear() + '-' + pad(d.getUTCMonth() + 1) + '-' + pad(d.getUTCDate()) +
         'T' + pad(d.getUTCHours()) + ':' + pad(d.getUTCMinutes()) + ':' + pad(d.getUTCSeconds()) + 'Z';
}

/**
 * 生成一次性的随机串，用作 SignatureNonce。
 *
 * @returns {string} 随机串
 */
function nonce() {
  return Date.now().toString(16) + Math.random().toString(16).slice(2, 12) +
         Math.random().toString(16).slice(2, 12);
}

/**
 * 拼出阿里云接口的公共请求参数。
 *
 * @param {object} opts
 * @param {string} opts.accessKeyId AccessKeyId
 * @param {string} opts.regionId    地域，如 cn-shanghai
 * @param {number} [opts.serverTimeMs] 服务器时间戳；不传就用本机时间
 * @returns {object} 公共参数
 */
function commonParams(opts) {
  var now = opts.serverTimeMs || Date.now();

  return {
    Format: 'JSON',
    Version: '2018-01-20',
    AccessKeyId: opts.accessKeyId,
    SignatureMethod: 'HMAC-SHA1',
    SignatureType: '',
    SignatureVersion: '1.0',
    SignatureNonce: nonce(),
    Timestamp: isoTimestamp(now),
    RegionId: opts.regionId
  };
}

module.exports = {
  quoteValue: quoteValue,
  quotePath: quotePath,
  sign: sign,
  isoTimestamp: isoTimestamp,
  nonce: nonce,
  commonParams: commonParams
};
