#!/usr/bin/env node
/**
 * 校验签名能否被阿里云接受 —— 在接进小程序之前先把链路打通。
 *
 * 用法：
 *   ALIBABA_CLOUD_ACCESS_KEY_ID=xxx ALIBABA_CLOUD_ACCESS_KEY_SECRET=yyy \
 *     node tools/verify-api.js
 *
 * 脚本会依次试几种「规范化查询串」的写法，把阿里云真正接受的那种标出来。
 * 确认之后，把 utils/aliyun-sign.js 里的写法对齐成那一种即可。
 *
 * 注意：AccessKeySecret 只从环境变量读，不写进代码、不打印。
 */

'use strict';

const path = require('path');

/* 小程序里 wx.arrayBufferToBase64 是原生 API，这里用 Node 的 Buffer 顶替 */
global.wx = {
  arrayBufferToBase64: (buf) => Buffer.from(new Uint8Array(buf)).toString('base64')
};

const sign = require(path.join(__dirname, '..', 'utils', 'aliyun-sign.js'));
const crypto = require(path.join(__dirname, '..', 'utils', 'sha1.js'));
const config = require(path.join(__dirname, '..', 'config', 'index.js'));

/* 优先用环境变量；没设就读 config/secret.js，和小程序用的是同一份 */
const AK = process.env.ALIBABA_CLOUD_ACCESS_KEY_ID || config.accessKeyId;
const SK = process.env.ALIBABA_CLOUD_ACCESS_KEY_SECRET || config.accessKeySecret;

if (!AK || !SK) {
  console.error('没有找到 AccessKey。二选一：');
  console.error('  A. 填进 config/secret.js（和小程序共用一份）');
  console.error('  B. 用环境变量：ALIBABA_CLOUD_ACCESS_KEY_ID=xxx ALIBABA_CLOUD_ACCESS_KEY_SECRET=yyy node tools/verify-api.js');
  process.exit(2);
}

console.log('使用 AccessKeyId:', AK.slice(0, 4) + '****' + AK.slice(-2), '（密钥不打印）\n');

const ENDPOINT = process.env.IOT_ENDPOINT || config.endpoint;
const REGION = process.env.IOT_REGION || config.regionId;

/**
 * 组装公共参数 + 接口参数。
 */
function buildParams(withSignatureType) {
  const params = {
    AccessKeyId: AK,
    Action: 'QueryDevicePropertyStatus',
    DeviceName: config.deviceName,
    Format: 'JSON',
    IotInstanceId: config.iotInstanceId,
    ProductKey: config.productKey,
    RegionId: REGION,
    SignatureMethod: 'HMAC-SHA1',
    SignatureNonce: sign.nonce(),
    SignatureVersion: '1.0',
    Timestamp: sign.isoTimestamp(Date.now()),
    Version: '2018-01-20'
  };

  if (withSignatureType) {
    params.SignatureType = '';
  }

  return params;
}

/**
 * 各种规范化写法。
 *
 * - doc  ：官方《签名机制》文档的写法，参数里不带 SignatureType
 * - sdk  ：带 SignatureType=（空值），规范串里是一个空段
 * - sdk2 ：带 SignatureType=，且空值后面多一个分隔符
 */
const VARIANTS = {
  doc: (params) => sign.sign(params, SK, 'POST'),
  sdk: (params) => sign.sign(params, SK, 'POST'),
  sdk2: (params) => {
    const signed = sign.sign(params, SK, 'POST');
    const cqs = signed.canonicalQueryString.replace('SignatureType=&', 'SignatureType=&&');
    const stringToSign = 'POST&%2F&' + sign.quotePath(cqs);
    const signature = crypto.base64(
      crypto.hmacSha1(crypto.utf8Bytes(SK + '&'), crypto.utf8Bytes(stringToSign))
    );
    return { canonicalQueryString: cqs, stringToSign, signature };
  }
};

/**
 * 发一次请求。
 */
function call(signed) {
  const url = `https://${ENDPOINT}/?${signed.canonicalQueryString}` +
              `&Signature=${sign.quoteValue(signed.signature)}`;

  return fetch(url, { method: 'POST' })
    .then((res) => res.text().then((text) => ({ status: res.status, text })));
}

async function main() {
  let winner = null;

  for (const name of Object.keys(VARIANTS)) {
    const params = buildParams(name !== 'doc');
    const signed = VARIANTS[name](params);
    const res = await call(signed);
    let body;
    try {
      body = JSON.parse(res.text);
    } catch (e) {
      body = { raw: res.text.slice(0, 400) };
    }

    const ok = res.status === 200 && body.Success !== false && !body.Code;
    console.log(`[${name}] HTTP ${res.status} ${ok ? '✅ 成功' : '❌ ' + (body.Code || '') + ' ' + (body.ErrorMessage || body.Message || '')}`);

    if (ok && !winner) {
      winner = name;
      console.log('\n阿里云接受的写法是：' + name);
      console.log('\n返回内容：');
      console.log(JSON.stringify(body, null, 2));
    }
  }

  if (!winner) {
    console.error('\n所有写法都没通过。若错误码是 SignatureDoesNotMatch，多半是 AccessKey 或密钥不对；');
    console.error('若是 Forbidden.RAM，说明 RAM 用户缺 iot:QueryDevicePropertyStatus 权限。');
    process.exit(1);
  }
}

main().catch((err) => {
  console.error('请求失败：', err.message);
  process.exit(1);
});
