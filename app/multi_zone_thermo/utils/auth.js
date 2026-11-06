/**
 * 云端认证：小程序用设备的管理口令登录。
 *
 * 小程序走的是阿里云云端接口，不经过设备的网页，所以网页那套登录对它无效 ——
 * 拿到 RAM AK 的人可以直接改目标温度，等于把加热器交出去。
 *
 * 这里让小程序把设备管理口令的 SHA-256 下发给设备（物模型的 authPwd 属性），
 * 设备拿它跟 NVS 里存的那个哈希比对：
 *   一样 → 本次开机的云端下发放行
 *   不一样 → 整条拒绝，设备回读 authOk=false，小程序提示密码错误、重新输入
 *
 * 密码和网页那边是同一个：设备 NVS 里只有一份哈希，网页和小程序都比它。
 * 小程序本地存的也是这份哈希（不是明文），放在微信沙箱里。
 *
 * 下发的是哈希而不是明文，明文不过云。
 *
 * **未登录就什么都看不到**：读和写都走 ensure()，未登录一律把人送去登录页。
 */

'use strict';

var sha256 = require('./sha256.js');

/** 本地沙箱里存口令哈希的键 */
var STORAGE_KEY = 'mzt_pwd_hash';

/** 本地保存的口令哈希（SHA-256 十六进制） */
var digest = '';

/** 设备是否已确认认证通过 */
var authed = false;

/** 认证后最多等几轮快照 */
var AUTH_POLL_TIMES = 6;

/** 每轮间隔（毫秒） */
var AUTH_POLL_GAP_MS = 700;

/** 登录页的路径 */
var LOGIN_PAGE = '/pages/login/login';

/**
 * 取 iot-api。
 *
 * 延迟 require：iot-api 顶层要 require 本模块，本模块再顶层 require 它
 * 就成了循环引用。这里放在函数里require，调用时两个模块都已加载完。
 *
 * @returns {object} iot-api 模块
 */
function iotApi() {
  return require('./iot-api.js');
}

/**
 * 从本地沙箱读回口令哈希。
 *
 * @returns {string} 哈希，没有就是空串
 */
function load() {
  if (typeof wx === 'undefined' || !wx.getStorageSync) {
    return digest;
  }
  try {
    digest = wx.getStorageSync(STORAGE_KEY) || '';
  } catch (e) {
    console.warn('[auth] 读本地沙箱失败:', e);
    digest = '';
  }
  return digest;
}

/**
 * 存口令哈希到本地沙箱。
 *
 * @param {string} d SHA-256 十六进制
 */
function save(d) {
  digest = d;
  if (typeof wx !== 'undefined' && wx.setStorageSync) {
    try {
      wx.setStorageSync(STORAGE_KEY, d);
    } catch (e) {
      console.warn('[auth] 写本地沙箱失败:', e);
    }
  }
}

/**
 * 清掉本地保存的口令哈希。
 */
function clear() {
  digest = '';
  authed = false;
  if (typeof wx !== 'undefined' && wx.removeStorageSync) {
    try {
      wx.removeStorageSync(STORAGE_KEY);
    } catch (e) {
      console.warn('[auth] 清本地沙箱失败:', e);
    }
  }
}

/**
 * 算口令的哈希。
 *
 * @param {string} password 明文口令
 * @returns {string} SHA-256 小写十六进制
 */
function hashOf(password) {
  return sha256.hex(password);
}

/**
 * 当前是否已认证。
 *
 * @returns {boolean} true 表示设备已确认
 */
function isAuthed() {
  return authed;
}

/**
 * 云端物模型里是不是还没有 authPwd 属性。
 *
 * 云端物模型要发布之后平台才认这个属性，没发布时平台会回
 * iot.prod.QueryPropertyNotFound 把整条下发拒掉。
 *
 * 这时设备那边的门禁一定也是关着的（门禁要认证成功过一次才启用），
 * 所以照常放行，不能把用户堵死。
 *
 * @param {object} err 请求错误
 * @returns {boolean} true 表示属性还不存在
 */
function isPropertyMissing(err) {
  if (!err) {
    return false;
  }
  var code = String(err.code || '');
  return code.indexOf('PropertyNotFound') >= 0 || code.indexOf('iot.prod') >= 0;
}

/**
 * 生成一次认证尝试的随机串。
 *
 * 它不是安全令牌，只是用来把「这次尝试的结果」和云端里的旧结果区分开。
 *
 * @returns {string} 16 个十六进制字符
 */
function makeToken() {
  var text = '';
  var i;

  for (i = 0; i < 16; i++) {
    text += ('0' + Math.floor(Math.random() * 16).toString(16)).slice(-1);
  }
  return text;
}

/**
 * 轮询快照，等设备回读这次尝试的结果。
 *
 * **不能只看 authOk**：认证成功时 authOk=1 会留在云端，下次输错密码时，
 * 设备回话还没到（约 200ms），读到的就是上一次留下的旧值 1 ——
 * 会把「密码错误」当成「登录成功」。
 *
 * 而且阿里云的属性入库比 MQTT 投递慢一拍，所以「结果变了没」这种判断也不可靠
 * （基准值可能落后一次尝试，上一次尝试的报文这时才落地）。
 *
 * 靠随机串才稳：设备把结果**连着随机串**一起报回来，
 * 只有带自己随机串的那一条才是这次尝试的结果。
 *
 * @param {string} token 本次尝试的随机串
 * @returns {Promise<boolean>} true 表示设备认这个口令
 */
function waitAuthResult(token) {
  var tries = 0;
  var prefix = token + ':';

  function once() {
    return iotApi().querySnapshotRaw().then(function (snap) {
      var value = (snap && snap.authPwd) ? String(snap.authPwd) : '';

      if (value.indexOf(prefix) === 0) {
        /* 是我这次尝试的结果 */
        return value.slice(prefix.length) === 'ok';
      }
      tries++;
      if (tries >= AUTH_POLL_TIMES) {
        /* 设备没反应：多半是它不在线 */
        return false;
      }
      return new Promise(function (resolve) {
        setTimeout(resolve, AUTH_POLL_GAP_MS);
      }).then(once);
    });
  }

  return once();
}

/**
 * 下发口令哈希，等设备回话。
 *
 * @param {string} d 口令哈希
 * @returns {Promise<boolean>} true 表示设备认这个口令
 */
function authenticate(d) {
  var token = makeToken();

  return iotApi().setAuthDigest(d, token).then(function () {
    /* 平台收下了这条 → 设备会回 "<token>:ok|fail" */
    return waitAuthResult(token);
  }).catch(function (err) {
    /* 平台拒收：多半是云端物模型里还没发布 authPwd 属性。
       那时设备门禁也是关着的，不算认证失败。 */
    if (isPropertyMissing(err)) {
      console.warn('[auth] 云端物模型里还没有 authPwd 属性，跳过认证');
      return false;
    }
    throw err;
  });
}

/**
 * 用指定口令登录。
 *
 * @param {string} password 明文口令
 * @returns {Promise<boolean>} true 表示设备认这个口令
 */
function login(password) {
  var d = hashOf(password);

  return authenticate(d).then(function (ok) {
    if (ok) {
      save(d);
      authed = true;
    }
    return ok;
  });
}

/**
 * 用本机存的口令静默试一次，不成功也不跳登录页。
 *
 * 启动时用这个：口令存着就直接进，存着但设备不认（比如改了密码），
 * 再把用户领去登录页输一遍。
 *
 * @returns {Promise<boolean>} true 表示已认证
 */
function trySilent() {
  if (authed) {
    return Promise.resolve(true);
  }
  if (!digest) {
    return Promise.resolve(false);
  }

  return authenticate(digest).then(function (ok) {
    if (ok) {
      authed = true;
    }
    return ok;
  }).catch(function (err) {
    console.warn('[auth] 静默认证失败:', err);
    return false;
  });
}

/**
 * 跳登录页。
 *
 * 用 redirectTo 而不是 navigateTo：登录页会把当前页替换掉，
 * 用户没法「返回」到没登录的界面。
 */
function goLogin() {
  wx.redirectTo({ url: LOGIN_PAGE });
}

/**
 * 确保已认证，可以读数据、下发设置了。
 *
 * 没登录就直接把人送去登录页 —— 小程序是**整个**锁住的：
 * 看温度、改设置都要先登录。
 *
 * 返回的 Promise 永不结束：页面已经被 redirectTo 销毁了，
 * 等下去也没人来取结果（跟网页遇到 401 时一个路子）。
 *
 * @returns {Promise} 已认证后 resolve
 */
function ensure() {
  if (authed) {
    return Promise.resolve();
  }
  goLogin();
  return new Promise(function () {});
}

/**
 * 快照回来了。
 *
 * 设备重启后认证就失效了（认证状态在设备内存里），这时把人送回登录页 ——
 * 未登录就不给看数据，这是小程序的门禁。
 *
 * @param {object} snap 属性快照
 */
function onSnapshot(snap) {
  if (!snap || snap.authOk !== false) {
    return;
  }
  /* 只有「本来是登录的，现在不是」才跳 —— 刚启动时本来就是未登录状态，
     那时已经在登录流程里了，不用再跳一次 */
  if (authed) {
    authed = false;
    goLogin();
  }
}

module.exports = {
  load: load,
  save: save,
  clear: clear,
  hashOf: hashOf,
  isAuthed: isAuthed,
  onSnapshot: onSnapshot,
  login: login,
  trySilent: trySilent,
  ensure: ensure
};
