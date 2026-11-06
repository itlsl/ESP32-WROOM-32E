/**
 * 零依赖的 SHA-256。
 *
 * 小程序没有 node 的 crypto，也没有 WebCrypto，只能自己算。
 *
 * 用途只有一个：算设备管理口令的哈希。小程序要把这个哈希下发给设备，
 * 设备拿它跟 NVS 里存的那个哈希比对 —— 所以这里的输出必须和设备那边
 * （固件用 PSA 的 SHA-256）逐字节一致：同样的 UTF-8 输入、同样的小写十六进制。
 *
 * UTF-8 编码直接用 sha1.js 里那份，两处各写一份迟早会对不上。
 */

'use strict';

var utf8Bytes = require('./sha1.js').utf8Bytes;

/** SHA-256 的 64 个常数 */
var K = [
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
  0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
  0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
  0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
  0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
  0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
  0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
  0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
  0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
  0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
  0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
  0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
  0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
];

/**
 * 32 位循环右移。
 *
 * @param {number} x 待旋转的值
 * @param {number} n 位数
 * @returns {number} 旋转后的值
 */
function rotr(x, n) {
  return ((x >>> n) | (x << (32 - n))) | 0;
}

/**
 * 计算 SHA-256 摘要。
 *
 * @param {number[]} bytes 输入字节
 * @returns {number[]} 32 字节摘要
 */
function sha256Bytes(bytes) {
  var h = [
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
  ];

  var msg = bytes.slice();
  var bitLen = msg.length * 8;

  msg.push(0x80);
  while (msg.length % 64 !== 56) {
    msg.push(0);
  }

  /* 长度按 64 位大端追加 */
  var hi = Math.floor(bitLen / 4294967296);
  var lo = bitLen >>> 0;
  msg.push(
    (hi >>> 24) & 255, (hi >>> 16) & 255, (hi >>> 8) & 255, hi & 255,
    (lo >>> 24) & 255, (lo >>> 16) & 255, (lo >>> 8) & 255, lo & 255
  );

  var w = new Array(64);
  var i;
  var t;

  for (i = 0; i < msg.length; i += 64) {
    for (t = 0; t < 16; t++) {
      w[t] = (msg[i + t * 4] << 24) | (msg[i + t * 4 + 1] << 16) |
             (msg[i + t * 4 + 2] << 8) | msg[i + t * 4 + 3];
    }
    for (t = 16; t < 64; t++) {
      var s0 = rotr(w[t - 15], 7) ^ rotr(w[t - 15], 18) ^ (w[t - 15] >>> 3);
      var s1 = rotr(w[t - 2], 17) ^ rotr(w[t - 2], 19) ^ (w[t - 2] >>> 10);
      w[t] = (w[t - 16] + s0 + w[t - 7] + s1) | 0;
    }

    var a = h[0];
    var b = h[1];
    var c = h[2];
    var d = h[3];
    var e = h[4];
    var f = h[5];
    var g = h[6];
    var hh = h[7];

    for (t = 0; t < 64; t++) {
      var S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      var ch = (e & f) ^ (~e & g);
      var t1 = (hh + S1 + ch + K[t] + w[t]) | 0;
      var S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      var maj = (a & b) ^ (a & c) ^ (b & c);
      var t2 = (S0 + maj) | 0;

      hh = g;
      g = f;
      f = e;
      e = (d + t1) | 0;
      d = c;
      c = b;
      b = a;
      a = (t1 + t2) | 0;
    }

    h[0] = (h[0] + a) | 0;
    h[1] = (h[1] + b) | 0;
    h[2] = (h[2] + c) | 0;
    h[3] = (h[3] + d) | 0;
    h[4] = (h[4] + e) | 0;
    h[5] = (h[5] + f) | 0;
    h[6] = (h[6] + g) | 0;
    h[7] = (h[7] + hh) | 0;
  }

  /* 摘要按大端序展开成字节 */
  var out = [];
  for (i = 0; i < 8; i++) {
    out.push((h[i] >>> 24) & 255);
    out.push((h[i] >>> 16) & 255);
    out.push((h[i] >>> 8) & 255);
    out.push(h[i] & 255);
  }
  return out;
}

/**
 * 算字符串的 SHA-256，返回小写十六进制。
 *
 * @param {string} str 待计算的字符串（按 UTF-8 编码后参与计算）
 * @returns {string} 64 个小写十六进制字符
 */
function hex(str) {
  var bytes = sha256Bytes(utf8Bytes(str));
  var text = '';
  var i;

  for (i = 0; i < bytes.length; i++) {
    text += ('0' + bytes[i].toString(16)).slice(-2);
  }
  return text;
}

module.exports = {
  sha256Bytes: sha256Bytes,
  hex: hex
};
