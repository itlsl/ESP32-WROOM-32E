#!/usr/bin/env node
/**
 * 用 OpenAPI 更新云端物模型 —— 不用进阿里云控制台。
 *
 * 物模型改了（加属性、改类型）之后跑这个脚本：
 *
 *   node tools/update-thing-model.js            # 用 cloud/tsl.json 导入并发布
 *   node tools/update-thing-model.js v1.0.2     # 指定发布版本号
 *   node tools/update-thing-model.js --check    # 只看云端现在是什么，不改
 *
 * 做的事（对应控制台「产品 → 功能定义 → 导入物模型 → 发布上线」）：
 *   1. GetThingModelTsl   读一份云端现有的物模型，存成备份（改坏了能还原）
 *   2. ImportThingModelTsl 用 cloud/tsl.json 整份导入
 *   3. PublishThingModel  发布上线（不发布平台不认新属性）
 *   4. GetThingModelTsl   回读，确认新属性在云端
 *
 * 注意：
 *   - 只改**物模型**，不碰设备、不碰三元组
 *   - AccessKey 从环境变量或 config/secret.js 读，**不打印**
 *   - 需要的 RAM 权限：iot:GetThingModelTsl / iot:ImportThingModelTsl /
 *     iot:PublishThingModel（缺哪个会回 Forbidden.RAM）
 */

'use strict';

const path = require('path');
const fs = require('fs');

const ROOT = path.join(__dirname, '..');

/* 小程序里 wx.arrayBufferToBase64 是原生 API，这里用 Node 的 Buffer 顶替 */
global.wx = {
  arrayBufferToBase64: (buf) => Buffer.from(new Uint8Array(buf)).toString('base64')
};

const sign = require(path.join(ROOT, 'utils', 'aliyun-sign.js'));
const config = require(path.join(ROOT, 'config', 'index.js'));

const AK = process.env.ALIBABA_CLOUD_ACCESS_KEY_ID || config.accessKeyId;
const SK = process.env.ALIBABA_CLOUD_ACCESS_KEY_SECRET || config.accessKeySecret;

const TSL_FILE = path.join(ROOT, 'cloud', 'tsl.json');
const BACKUP_FILE = path.join(ROOT, 'cloud', 'tsl.backup.json');

/**
 * 调一次阿里云 OpenAPI。
 *
 * @param {string} action 操作名
 * @param {object} extra 额外参数
 * @returns {Promise<object>} 响应体
 */
function call(action, extra) {
  const params = Object.assign({
    AccessKeyId: AK,
    Action: action,
    DeviceName: config.deviceName,
    Format: 'JSON',
    IotInstanceId: config.iotInstanceId,
    ProductKey: config.productKey,
    RegionId: config.regionId,
    SignatureMethod: 'HMAC-SHA1',
    SignatureNonce: sign.nonce(),
    SignatureVersion: '1.0',
    Timestamp: sign.isoTimestamp(Date.now()),
    Version: '2018-01-20'
  }, extra || {});

  const signed = sign.sign(params, SK, 'POST');
  const url = 'https://' + config.endpoint + '/?' + signed.canonicalQueryString +
              '&Signature=' + sign.quoteValue(signed.signature);

  return fetch(url, { method: 'POST' })
    .then((res) => res.text().then((text) => {
      let body;
      try {
        body = JSON.parse(text);
      } catch (e) {
        body = { raw: text.slice(0, 400) };
      }
      return { status: res.status, body: body };
    }));
}

/**
 * 调一次并检查有没有报错。
 *
 * @param {string} action 操作名
 * @param {object} extra 额外参数
 * @returns {Promise<object>} 响应体
 */
async function callOrFail(action, extra) {
  const res = await call(action, extra);
  if (res.status !== 200 || res.body.Code) {
    const msg = res.body.ErrorMessage || res.body.Message || '';
    throw new Error(action + ' 失败：' + (res.body.Code || ('HTTP ' + res.status)) + ' ' + msg);
  }
  return res.body;
}

/**
 * 读云端现在的物模型。
 *
 * @returns {Promise<object>} 物模型对象
 */
async function getModel() {
  const body = await callOrFail('GetThingModelTsl');
  return JSON.parse(body.Data.TslStr);
}

/**
 * 主流程。
 */
async function main() {
  if (!AK || !SK) {
    console.error('没有找到 AccessKey。');
    console.error('  A. 填进 config/secret.js');
    console.error('  B. 用环境变量：ALIBABA_CLOUD_ACCESS_KEY_ID=xxx ALIBABA_CLOUD_ACCESS_KEY_SECRET=yyy');
    process.exit(2);
  }

  const args = process.argv.slice(2);
  const checkOnly = args.indexOf('--check') >= 0;
  const version = args.filter((a) => a.indexOf('--') !== 0)[0] || 'v1.0.2';

  console.log('ProductKey:', config.productKey, '| DeviceName:', config.deviceName);

  /* 1. 备份云端现有的物模型 —— 改坏了靠它还原 */
  const current = await getModel();
  fs.writeFileSync(BACKUP_FILE, JSON.stringify(current, null, 2));
  console.log('已备份云端物模型 →', path.relative(ROOT, BACKUP_FILE),
              '（', current.properties.length, '个属性 ）');

  if (checkOnly) {
    console.log('\n云端当前的属性：');
    current.properties.forEach((p) => {
      console.log('  ', p.identifier.padEnd(14), p.dataType.type.padEnd(7), p.accessMode);
    });
    return;
  }

  /* 2. 导入本地这份 */
  const tsl = fs.readFileSync(TSL_FILE, 'utf8');
  await callOrFail('ImportThingModelTsl', { TslStr: tsl });
  console.log('已导入', path.relative(ROOT, TSL_FILE));

  /* 3. 发布上线 —— 不发布平台不认新属性 */
  await callOrFail('PublishThingModel', { ModelVersion: version });
  console.log('已发布', version);

  /* 4. 回读确认 */
  const after = await getModel();
  const local = JSON.parse(tsl);
  const localIds = local.properties.map((p) => p.identifier);
  const cloudIds = after.properties.map((p) => p.identifier);
  const missing = localIds.filter((id) => cloudIds.indexOf(id) < 0);

  console.log('\n云端现有', after.properties.length, '个属性');
  if (missing.length) {
    console.error('❌ 云端缺少：', missing.join(', '));
    process.exit(1);
  }
  console.log('✅ 与本地一致');

  /* 新加的属性单独列一下，方便确认 */
  const added = localIds.filter((id) => current.properties.every((p) => p.identifier !== id));
  if (added.length) {
    console.log('本次新增：', added.join(', '));
  }
}

main().catch((err) => {
  console.error('\n', err.message);
  process.exit(1);
});
