/**
 * 零依赖的 SHA-1 / HMAC-SHA1 / UTF-8 编码。
 *
 * 小程序没有 node 的 crypto，也没有 WebCrypto，只能自己算。
 * 这里只服务于阿里云 OpenAPI 的 HMAC-SHA1 签名，按 FIPS 180-4 实现。
 */

'use strict';

/**
 * 把字符串按 UTF-8 编码成字节数组。
 *
 * @param {string} str 待编码字符串
 * @returns {number[]} 每个字节的数值
 */
function utf8Bytes(str) {
  var out = [];
  var i;
  var c;

  for (i = 0; i < str.length; i++) {
    c = str.charCodeAt(i);

    if (c < 0x80) {
      out.push(c);
    } else if (c < 0x800) {
      out.push(0xc0 | (c >> 6), 0x80 | (c & 63));
    } else if (c >= 0xd800 && c <= 0xdbff && i + 1 < str.length) {
      /* 代理对：合并成一个码点后按 4 字节编码 */
      var c2 = str.charCodeAt(i + 1);
      var cp = 0x10000 + ((c - 0xd800) << 10) + (c2 - 0xdc00);
      i++;
      out.push(
        0xf0 | (cp >> 18),
        0x80 | ((cp >> 12) & 63),
        0x80 | ((cp >> 6) & 63),
        0x80 | (cp & 63)
      );
    } else {
      out.push(0xe0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
    }
  }

  return out;
}

/**
 * 计算 SHA-1 摘要。
 *
 * @param {number[]} bytes 输入字节
 * @returns {number[]} 20 字节摘要
 */
function sha1Bytes(bytes) {
  var h0 = 0x67452301;
  var h1 = 0xefcdab89;
  var h2 = 0x98badcfe;
  var h3 = 0x10325476;
  var h4 = 0xc3d2e1f0;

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

  var w = new Array(80);
  var i;
  var j;

  for (i = 0; i < msg.length; i += 64) {
    for (j = 0; j < 16; j++) {
      w[j] = (msg[i + 4 * j] << 24) | (msg[i + 4 * j + 1] << 16) |
             (msg[i + 4 * j + 2] << 8) | msg[i + 4 * j + 3];
    }
    for (j = 16; j < 80; j++) {
      var n = w[j - 3] ^ w[j - 8] ^ w[j - 14] ^ w[j - 16];
      w[j] = (n << 1) | (n >>> 31);
    }

    var a = h0;
    var b = h1;
    var c = h2;
    var d = h3;
    var e = h4;

    for (j = 0; j < 80; j++) {
      var f;
      var k;

      if (j < 20) {
        f = (b & c) | (~b & d);
        k = 0x5a827999;
      } else if (j < 40) {
        f = b ^ c ^ d;
        k = 0x6ed9eba1;
      } else if (j < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8f1bbcdc;
      } else {
        f = b ^ c ^ d;
        k = 0xca62c1d6;
      }

      var t = (((a << 5) | (a >>> 27)) >>> 0) + f + e + k + w[j];
      t = t >>> 0;

      e = d;
      d = c;
      c = ((b << 30) | (b >>> 2)) >>> 0;
      b = a;
      a = t;
    }

    h0 = (h0 + a) >>> 0;
    h1 = (h1 + b) >>> 0;
    h2 = (h2 + c) >>> 0;
    h3 = (h3 + d) >>> 0;
    h4 = (h4 + e) >>> 0;
  }

  return [
    (h0 >>> 24) & 255, (h0 >>> 16) & 255, (h0 >>> 8) & 255, h0 & 255,
    (h1 >>> 24) & 255, (h1 >>> 16) & 255, (h1 >>> 8) & 255, h1 & 255,
    (h2 >>> 24) & 255, (h2 >>> 16) & 255, (h2 >>> 8) & 255, h2 & 255,
    (h3 >>> 24) & 255, (h3 >>> 16) & 255, (h3 >>> 8) & 255, h3 & 255,
    (h4 >>> 24) & 255, (h4 >>> 16) & 255, (h4 >>> 8) & 255, h4 & 255
  ];
}

/**
 * 计算 HMAC-SHA1。
 *
 * @param {number[]} keyBytes 密钥字节
 * @param {number[]} msgBytes 消息字节
 * @returns {number[]} 20 字节摘要
 */
function hmacSha1(keyBytes, msgBytes) {
  var key = keyBytes.length > 64 ? sha1Bytes(keyBytes) : keyBytes;
  var oKey = [];
  var iKey = [];
  var i;

  for (i = 0; i < 64; i++) {
    var b = key[i] || 0;
    oKey.push(b ^ 0x5c);
    iKey.push(b ^ 0x36);
  }

  var inner = sha1Bytes(iKey.concat(msgBytes));

  return sha1Bytes(oKey.concat(inner));
}

/**
 * 把字节数组编码成 Base64 字符串。
 *
 * 用小程序原生的 wx.arrayBufferToBase64，不引第三方 base64 库。
 *
 * @param {number[]} bytes 输入字节
 * @returns {string} Base64 文本
 */
function base64(bytes) {
  var u8 = new Uint8Array(bytes.length);
  var i;

  for (i = 0; i < bytes.length; i++) {
    u8[i] = bytes[i];
  }

  return wx.arrayBufferToBase64(u8.buffer);
}

module.exports = {
  utf8Bytes: utf8Bytes,
  sha1Bytes: sha1Bytes,
  hmacSha1: hmacSha1,
  base64: base64
};
