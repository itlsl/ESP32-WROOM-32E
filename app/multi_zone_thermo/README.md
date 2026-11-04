# 微信小程序 —— 6 路多温区温控

`multi_zone_thermo` 固件配套的微信小程序。界面与固件自带的局域网网页保持一致，
数据从阿里云物联网平台取，因此在任何能上网的地方都能看温度、控温度。

- 形态：原生微信小程序，**零构建、零 npm 依赖**，用微信开发者工具直接导入本目录
- 读：`QueryDevicePropertyStatus`（一次拿回全部物模型属性快照）
- 写：`SetDeviceProperty`（平台把设置值以 `thing.property.set` 下发给设备，固件收到即生效并回读上报）
- 物模型属性沿用固件现有的 24 个，无需在云端另建一套

---

## 1. 它能干什么

| 功能 | 说明 |
|------|------|
| 远程看温度 | 6 路实测温度，4 秒轮询一次云端快照 |
| 远程控温度 | 目标温度 ±1℃ 步进、总开关、运行模式（自动 / 制热 / 节能） |
| 启用温室 | 6 路独立开关，未启用的路不参与温控 |
| 定时开关 | 最多 8 条，到点自动开关整机温控 |
| 异常提示 | 没插传感器的通道显示 `--` + 红色「传感器异常」徽标，且不加热 |
| 上限设置 | 目标温度上限 0~100℃，固件按上限执行并回读纠正 |
| 继电器调试 | 手动接管任意一路的加热继电器，检查接线（对应网页的 `/debug`） |

各页版式与固件网页一一对应：首页对应 `/`，设置页对应 `/settings`，
「启用的温室」对应 `/zones`，「定时设置」对应 `/timer`，「云端接入」对应 `/aliyun`，
「继电器调试」对应 `/debug`。

暂未覆盖（后续可加）：实时曲线。

---

## 2. 硬件接线

小程序本身不碰硬件，传感器、继电器、OLED 的接线见固件侧
[`multi_zone_thermo/README.md`](../../multi_zone_thermo/README.md) 第 2 节。

要远程用，前提是：设备已连上 WiFi、已在阿里云物联网平台完成产品/设备注册与物模型发布。

---

## 3. 目录结构

```
app/multi_zone_thermo/
├── project.config.json     开发者工具项目配置
├── app.js / app.json / app.wxss
├── config/
│   ├── default.js          ProductKey / DeviceName / 实例 ID / 域名（入库）
│   ├── secret.example.js   AccessKey 配置模板（入库）
│   ├── secret.js           实际密钥（不入库）
│   └── index.js            合并上面两份
├── cloud/
│   └── tsl.json            云端物模型定义，控制台可导入
├── utils/
│   ├── sha1.js             零依赖 SHA-1 / HMAC-SHA1（小程序没有 crypto）
│   ├── aliyun-sign.js      阿里云 RPC 签名
│   ├── aliyun-request.js   拼 URL、发请求、统一错误处理
│   ├── iot-api.js          读快照 / 下发属性
│   └── props.js            属性常量、快照解析、下发拼装
├── pages/
│   ├── index/              首页（实时数据 + 温室配置）
│   ├── zones/              启用的温室
│   ├── timer/              定时设置
│   ├── settings/           设置
│   ├── cloud/              云端接入（只读）
│   └── debug/              继电器调试
└── tools/
    ├── check-signature.js  签名离线自检
    └── verify-api.js       用真 AccessKey 验证接口
```

---

## 4. 跑起来

### 4.1 填 AccessKey

编辑 `config/secret.js`，把 `accessKeyId` / `accessKeySecret` 换成 RAM 用户的值。

> `secret.js` 已被仓库根的 `.gitignore` 挡住，不会进版本库。
> 如果是新克隆的仓库，这个文件不存在，先 `cp config/secret.example.js config/secret.js` ——
> 小程序的 `require` 是编译期静态解析的，**缺这个文件会直接编译失败**，不是运行时才报错。

在阿里云 RAM 里给这个用户授两个 action 就够：

```
iot:QueryDevicePropertyStatus
iot:SetDeviceProperty
```

### 4.2 核对设备信息

`config/default.js` 里是 ProductKey、DeviceName、实例 ID、接口域名。
**实例 ID 以控制台「实例概览」页显示的为准**，填错会报 `iot.system.InstanceNotFound`。

### 4.3 确认云端物模型已定义

小程序读不到数据时，先别怀疑代码 —— 很可能是云端产品没定义物模型。
用控制台「产品 → 功能定义」核对，或直接看快照是不是空的：

```bash
node tools/verify-api.js     # 返回的 PropertyStatusInfo 为空就是没定义
```

`cloud/tsl.json` 是这份产品的物模型定义（24 个属性，与固件
`components/aliyun_thing/aliyun_thing.c` 一一对应，属性清单见第 7 节），可在控制台
「功能定义 → 导入物模型」导入后点「发布上线」。导入后设备下一轮上报（≤5 秒）就会有数据。

### 4.4 导入开发者工具

微信开发者工具 → 导入项目 → 选 `app/multi_zone_thermo/` 目录。

`project.config.json` 里已经设了 `"urlCheck": false`（等价于勾选「不校验合法域名」），
导入后即可直接调试。AppID 先用测试号也行，正式发布再换成自己的。

### 4.5 先验签名再联调（可选但推荐）

小程序里没法跑命令行，所以提供了两个 Node 脚本：

```bash
# 离线自检：确认签名实现与阿里云官方文档逐字符一致（不需要任何密钥）
node tools/check-signature.js

# 真实验证：用 config/secret.js 里的 AccessKey 打一次阿里云接口，确认能拿到设备属性
node tools/verify-api.js
```

`verify-api.js` 会依次试几种「规范化查询串」的写法并告诉你阿里云接受哪一种。
若它报的是 `SignatureDoesNotMatch`，先检查 AccessKey 和密钥；
若是 `Forbidden.RAM`，说明 RAM 用户缺权限。

---

## 5. 页面说明

| 页面 | 路由 | 内容 |
|------|------|------|
| 首页 · 实时数据 | `pages/index` | 各温室实测温度、加热中 / 传感器异常 / 已达标徽标；4 秒轮询一次 |
| 首页 · 温室配置 | `pages/index` | 目标温度加减、整机温控总开关、运行模式、定时设置入口 |
| 启用的温室 | `pages/zones` | 6 行开关，点一下立即生效（未启用的路不参与温控） |
| 定时设置 | `pages/timer` | 新增 / 删除 / 启停，最多 8 条 |
| 设置 | `pages/settings` | 最高温度上限加减、各功能入口、立即刷新 |
| 云端接入 | `pages/cloud` | 只读展示 AccessKey 与设备标识 |
| 继电器调试 | `pages/debug` | 手动接管各路加热继电器（对应网页的 `/debug`） |

徽标是**三态**的，不能只按「加热 / 不加热」二分：

| 状态 | 徽标 | 含义 |
|------|------|------|
| 有读数且未加热 | 已达标（蓝） | 正常 |
| 有读数且在加热 | 加热中（橙红） | 正常 |
| 没有读数 | 传感器异常（红） | 传感器没插或读数无效，**这路不参与加热判定** |

### 继电器调试页（`pages/debug`）

对应固件网页的 `/debug`，用来手动开关各路加热继电器，检查接线。

- **进页先有挡板**：点「确定」后会把整机温控总开关关掉，避免温控逻辑同时改继电器状态。
  离开页面**不会**自动恢复，要恢复正常加热请回设置页重新开启。
- **每路一个按钮**，与网页同款单 toggle：「已开启 · 点此关闭」/「已关闭 · 点此开启」，
  点击在强制开（`manual=1`）与强制关（`manual=2`）之间切。
  手动接管期间该路不受温度判定、模式、整机总开关控制。
- **未启用的温室不给按钮**，只显示说明文字。网页那边后端会回 HTTP 400「该温室未启用」，
  云端这条路固件是静默忽略、拿不到错误，所以只能在界面上先拦掉。
- **接管状态不写 NVS**，设备重启后自动回到温控控制。
- **重新打开整机总开关会同时解除所有手动接管**（固件行为，网页也一样）：
  `zone_ctrl_set_power(true)` 发现之前是关的，就把每一路的 `manual` 清回自动。
  也就是说「回设置页把总开关打开」就是退出调试模式的办法。

> 与网页一致的已知限制：按钮只能在「强制开 / 强制关」之间切，
> **没有「交回自动」的入口**。想恢复自动只能重启设备
> （固件本身是支持 `manual=0` 的，是网页没给按钮）。

---

## 6. 配置项

`config/default.js`（入库，团队共享）：

| 配置 | 默认值 | 说明 |
|------|--------|------|
| `regionId` | `cn-shanghai` | 地域，设备在华东2 公共实例 |
| `endpoint` | `iot.cn-shanghai.aliyuncs.com` | OpenAPI 域名，**与设备的 MQTT 接入点不是一回事** |
| `iotInstanceId` | `iot-06z00ib7yk3zhca` | 物联网实例 ID，以控制台「实例概览」为准；没有则留空 |
| `productKey` | `k26mfdknpS0` | 设备三元组里的 ProductKey |
| `deviceName` | `SmartHub6` | 设备三元组里的 DeviceName |
| `pollIntervalMs` | `4000` | 轮询间隔。设备每 5 秒上报一次，快照滞后最多 5 秒 |
| `requestTimeoutMs` | `10000` | 单次请求超时 |

`config/secret.js`（**不入库**）：

| 配置 | 说明 |
|------|------|
| `accessKeyId` | RAM 用户的 AccessKeyId |
| `accessKeySecret` | RAM 用户的 AccessKeySecret |

---

## 7. 与固件的对应关系

物模型属性与固件侧的映射见 `multi_zone_thermo/components/aliyun_thing/aliyun_thing.c`：

| identifier | 类型 | 含义 |
|------------|------|------|
| `targetTemp` | float | 整机目标温度（6 路共用一个） |
| `powerSwitch` | bool | 整机温控总开关 |
| `mode` | int | 0 自动 / 3 制热 / 5 节能 |
| `maxTarget` | float | 目标温度上限 |
| `enabledMask` | int | 启用哪些温室，bit0~bit5 对应通道 1~6 |
| `temp1`~`temp6` | float | 各路实测温度（只读），传感器没插时上报 `-99` |
| `heater1`~`heater6` | bool | 各路加热继电器状态（只读） |
| `manual1`~`manual6` | int | 各路继电器手动接管：0 交回自动 / 1 强制开 / 2 强制关 |
| `schedule` | array | 定时表，最多 8 条，到点开关整机温控 |

物模型一共 24 个属性，`cloud/tsl.json` 就是这份定义，可直接在控制台导入。

下发的值格式有两条硬规矩（写在 `utils/props.js`）：

- **float 必须带一位小数**：`28` 会被阿里云拒，必须是 `28.0`。
- **bool 在线上是 int32**：`schedule` 里的 `enable` / `on` 必须写 `0/1`，写 `true/false` 会被平台过滤掉。

---

## 8. 已知限制

1. **设备离线时下发会丢**。固件的 MQTT 用 clean_session 且上行是 QoS 0，
   没有持久会话，平台不会在设备上线后补发。小程序会提示「请确认设备已连上阿里云」。
2. **写入是异步的**。`SetDeviceProperty` 返回成功只代表云端收到，设备还没执行。
   界面用**乐观更新**先显示用户点的值（约 1.2 秒后拉一次快照用设备的真实回读校准），
   实测真实值通常 500~900ms 就能从云端读到，所以用户基本感觉不到等待。
3. **定时任务是「整表替换」**。固件收到 `schedule` 后整张表覆盖，不是增量追加，
   所以小程序每次增删改都会把完整的表重新下发一遍；一条不合法整批拒绝。
   数组里的 `enable` / `on` 必须写 `0/1`（阿里云 bool 的底层类型是 int32，
   写 `true/false` 会被平台过滤掉）。
4. **小程序读不到设备时间**。设备时间靠 SNTP 校时（北京时间），云端没有这个属性，
   定时页只显示本机时间作为参考。
5. **AccessKeySecret 会打进小程序包**。小程序包可被反编译，等于把这组密钥公开。
   自用场景可以接受；要发布的话请走第 10 节的代理方案。
6. **没插传感器的通道显示 `--` 与「传感器异常」徽标**。固件识别出开路时上报 `-99` 哨兵值，
   小程序把它当没有读数（`utils/props.js` 里的 `TEMP_INVALID_C` 门槛），温度显示 `--`，
   徽标显示红色的「传感器异常」而不是「已达标」—— 后者会误导用户以为这路正常。
   该路同时不参与加热判定。web 端行为一致。
7. **云端温度曲线会有 `-99` 尖刺**。没插传感器的通道每轮都上报哨兵值，
   控制台曲线上看得到。将来做曲线功能时要过滤掉 `<= -50` 的点。

---

## 9. 常见问题

**明明填了 AccessKey，界面还提示「未配置」**

小程序的 `require` 是编译期静态打包的。在 WSL 里改完 `config/secret.js` 后，
Windows 侧的开发者工具常常收不到文件变更通知，跑的还是旧编译产物。

1. 点一次「编译」（`Ctrl+B`）；
2. 还不行就「工具 → 清缓存 → 全部清除」再编译；
3. 编译后看控制台，应该有一行 `[config] AccessKey 已配置: true`。

**界面全是 `--`，控制台也没有数据**

多半是云端产品没定义物模型，详见 4.3。

---

## 10. 真机与发布：request 合法域名

**体验版、正式版和真机预览都会强校验服务器域名白名单**；
`project.config.json` 里的 `urlCheck: false` 只对开发者工具模拟器有效，不随代码上传。
不配的话真机会报 `request:fail url not in domain list`。

request 合法域名只要求 **ICP 备案 + HTTPS**，没有域名归属权验证
（归属权验证是「业务域名 / web-view」才有的）。所以阿里云域名可以直接加：

1. 微信公众平台 →「开发管理」→「开发设置」→「服务器域名」
2. **request 合法域名** → 修改 → 添加 `iot.cn-shanghai.aliyuncs.com`

填写时只填域名，**不带端口、不带路径**；带不带 `https://` 都能添加成功，平台会自己归一化。
保存后 3–5 分钟生效。不生效就把小程序从「最近使用」里长按删掉再扫码，
而不是下拉刷新。

**想立刻验证是不是只剩白名单这一环**：体验版右上角「···」→「开发调试」→「打开调试」，
小程序会重启。手机端在调试模式下不校验服务器域名 —— 这时能出数据，
就说明代码和云端都通，只等白名单生效。

若平台拒绝该域名，两条备选：

- **微信云开发云函数**（最省事）：签名和请求放进云函数（Node 自带 crypto），
  小程序调 `wx.cloud.callFunction`，**不需要任何域名白名单**。
- **自有备案域名 + 反向代理**：`api.你的域名.com` 转发到阿里云，
  顺带把 AccessKey 从小程序包里挪走，解决密钥泄漏问题。

接口层已收敛在 `utils/aliyun-request.js` 一处，切通道只改这一个文件。

---

## 11. 开发记录

架构决策与踩坑记录在仓库根的 `memory/` 里：

- `memory/decisions.md` —— 为什么是现在这个设计
- `memory/gotchas.md` —— 踩过的坑与已知的「行不通的做法」
