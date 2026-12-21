# tools/production —— 产线预置

按台账 CSV 把「设备编号 + 阿里云三元组」写进设备的 NVS 分区。

## 流程

**第 1 步：填台账。** 复制 `device_template.csv` 成 `devices.csv`，用 WPS / Excel 打开填表，
一行一台设备：

| 编号 | ProductKey | DeviceName | DeviceSecret |
|---|---|---|---|
| 01 | k26mfdknpS0 | SmartHub6 | xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx |
| 02 | k26mfdknpS0 | SmartHub7 | xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx |

**第 2 步：烧固件。** 一份固件所有设备共用，用 `/esp32:build` + `/esp32:flash`。

**第 3 步：写身份。** 一次烧一台，`-f` 和 `-n` 都必填：

```bash
./provision.sh -f devices.csv -n 01            # 烧编号 01 那一台
./provision.sh -f devices.csv -n 02            # 换板子后烧 02
./provision.sh -f devices.csv -n 01 -p /dev/ttyUSB1   # 串口不是默认的 /dev/ttyUSB0 时
./provision.sh -h                              # 看帮助
```

| 选项 | 含义 |
|---|---|
| `-f <文件>` | 台账 CSV（**必填**） |
| `-n <编号>` | 只烧这一台（**必填**）；编号跟着命令走，不容易搞错烧的是哪台 |
| `-p <串口>` | 串口设备，默认取 `$ESPPORT`，再默认 `/dev/ttyUSB0` |
| `-h` | 显示帮助 |

不给 `-f` 或 `-n` 会直接报错退出，不会去碰板子。
台账里同一个编号出现多次也会报错（编号重复会让「哪台是哪台」彻底乱掉）。

**第 4 步：确认。** `/esp32:monitor` 看启动日志：
`设备编号 01，热点名 multi-zone-thermo-01`；手机热点列表里应出现 `multi-zone-thermo-01`，
屏幕右上角应显示 `#01`。

第 2、3 步顺序无所谓（都是离线写 flash），但**都必须做**：
只烧固件不写身份，设备会以「无编号」状态启动（热点名不带后缀、屏幕 `--`、日志一条警告），
产线一眼能看出来。

## ⚠️ 用 WPS / Excel 填表的两个坑

**编号列和 DeviceSecret 列必须先设成「文本」格式再填。**

| 不设文本的后果 | 例子 |
|---|---|
| 编号丢前导零 | 填 `01` 被改成 `1` → 热点名 `multi-zone-thermo-1`，跟机壳标签对不上 |
| 密钥变科学计数法 | 全数字的 DeviceSecret 被改成 `3.68E+31` → 密钥直接废掉 |

被改坏的行脚本会当场拒绝（校验不过），**不会写进设备**。所以填错了不会烧坏板子，
但会让那一行烧不了 —— 填表时注意就好。

`device_template.csv` 已经带 UTF-8 BOM，WPS 打开不会乱码；保存时选「CSV (逗号分隔)」。
脚本能识别 CRLF 换行。

## ⚠️ 两个必须知道的副作用

**1. 每次烧录都会覆盖整个 NVS 分区。**

WiFi 凭据、定时任务、目标温度、回差、启用温区、云端门禁全部会被清掉。
只用于新板子，或确实需要重置身份的板子。已经在用的设备别乱跑。

**2. 三元组是密钥。**

`devices.csv` 不要提交进 git —— `.gitignore` 已经挡住 `tools/production/*.csv`，
只放行 `device_template.csv`（里面是占位文字）。

## 参数校验

脚本与固件用同一套规则，不合规的行会被跳过并在开头汇总列出：

| 参数 | 规则 |
|---|---|
| 编号 | 1~8 位纯数字（`01` 保留前导零） |
| ProductKey / DeviceName | 1~32 字节 |
| DeviceSecret | 32 位十六进制 |

台账里可以有空行和 `#` 开头的注释行；表头行靠「第一列不是纯数字」自动识别，
写成中文表头没问题。

## 产线台账

`devices.csv` 本身就是台账，烧完别删 —— 返修、查云端、看屏幕时都靠它对应「编号 ↔ 三元组」。
编号与三元组必须一一对应、不能重号。返修换板时，新板子要重新走一遍上面的流程。

## 相关文件

- `provision.sh` —— 预置脚本
- `device_template.csv` —— 台账模板（占位文字，照着填）
- `components/device_id/` —— 固件里读编号的组件
