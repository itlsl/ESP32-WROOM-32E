#!/usr/bin/env node
/**
 * 离线自检：确认小程序的签名实现与阿里云官方《签名机制》文档完全一致。
 *
 * 用法：node tools/check-signature.js
 *
 * 不需要任何 AccessKey，只比对「待签名字符串」与文档里公开的那一份。
 */

'use strict';

const path = require('path');

global.wx = {
  arrayBufferToBase64: (buf) => Buffer.from(new Uint8Array(buf)).toString('base64')
};

const sign = require(path.join(__dirname, '..', 'utils', 'aliyun-sign.js'));

/* 阿里云官方《签名机制》文档的示例参数（nonce 文档里就是掩码值） */
const DOC_PARAMS = {
  AccessKeyId: 'testid',
  Action: 'DescribeDedicatedHosts',
  Format: 'XML',
  SignatureMethod: 'HMAC-SHA1',
  SignatureNonce: '3ee8c1b8-xxxx-xxxx-xxxx-xxxxxxxxxx',
  SignatureVersion: '1.0',
  Timestamp: '2016-02-23T12:46:24Z',
  Version: '2014-05-26'
};

/* 文档里给出的待签名字符串 */
const DOC_STRING_TO_SIGN =
  'GET&%2F&AccessKeyId%3Dtestid%26Action%3DDescribeDedicatedHosts%26Format%3DXML' +
  '%26SignatureMethod%3DHMAC-SHA1%26SignatureNonce%3D3ee8c1b8-xxxx-xxxx-xxxx-xxxxxxxxxx' +
  '%26SignatureVersion%3D1.0%26Timestamp%3D2016-02-23T12%253A46%253A24Z%26Version%3D2014-05-26';

const signed = sign.sign(DOC_PARAMS, 'testsecret', 'GET');

if (signed.stringToSign === DOC_STRING_TO_SIGN) {
  console.log('✅ 待签名字符串与阿里云官方文档逐字符一致');
  console.log('\n' + signed.stringToSign);
  process.exit(0);
}

console.error('❌ 与官方文档不一致');
console.error('\n本实现：' + signed.stringToSign);
console.error('\n官方文档：' + DOC_STRING_TO_SIGN);
process.exit(1);
