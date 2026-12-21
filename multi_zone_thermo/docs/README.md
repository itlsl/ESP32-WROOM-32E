# 文档素材目录（docs）

这里放 README 用到的图片、截图、架构图，随仓库提交。
空目录用 `.gitkeep` 占位，放入文件后可删掉 `.gitkeep`。

## 目录结构

```
multi_zone_thermo/
├── README.md
└── docs/
    ├── README.md                 本说明（命名 + 插入写法 + 待补清单）
    └── assets/
        ├── screenshots/          Web 界面截图、OLED 实拍、小程序截图
        ├── diagrams/             架构图、流程图
        ├── hardware/             整机图、电路板、接线图
        ├── videos/               视频封面、演示视频
        └── gifs/                 README 内嵌短动图（可选）
```

## 文件命名

英文小写 + 短横线，见名知意：

| 目录 | 命名示例 |
|---|---|
| `assets/screenshots/` | Web 用 `web` 前缀（`web实时数据.png`、`web阿里云接入.png`），小程序用 `微信小程序` 前缀（`微信小程序首页.jpg`），其余按页面名 |
| `assets/diagrams/` | `系统架构图.png`、`控制流程图.png`、`ota流程图.png` |
| `assets/hardware/` | `产品图.jpg`、`原理图.png`、`PCB.png`、`电路板.jpg`、`3D外壳.png`、`3D外壳预览.png` |
| `assets/videos/` | `视频封面.jpg`、`demo.mp4` |
| `assets/gifs/` | `demo.gif` |

> 截图补齐时**按 README 里写的名字存**，见下面的「待补素材清单」。

## 待补素材清单

README 里引用但当前还没有的文件，按需补齐（**文件名必须跟这里一字不差**）：

### Web 界面（`assets/screenshots/`）

| 路径 | 内容 | 状态 |
|---|---|---|
| `web实时数据.png` | 主面板「实时数据」页签 | ✅ 已有 |
| `web温室配置.png` | 主面板「温室配置」页签（目标温度 / 模式 / 电源 / ±1℃） | ✅ 已有 |
| `web启用的温室.png` | 启用的温室 `/zones`（勾选哪些温室装了加热器） | ⬜ **待补** |
| `web模式回差设置界面.png` | 模式回差 `/hyst` | ✅ 已有 |
| `web定时设置.png` | 定时设置 `/timer` | ✅ 已有 |
| `web继电器调试.png` | 继电器调试 `/debug` | ✅ 已有 |
| `web固件升级.png` | 固件 OTA `/ota` | ✅ 已有 |
| `web设置界面.png` | 设置 `/settings` | ✅ 已有 |
| `web网络配置.png` | 配网页 `/setup` | ✅ 已有 |
| `Web登陆界面.png` | 登录 `/login` | ✅ 已有 |
| `web阿里云接入.png` | 阿里云接入 `/aliyun` | ⬜ **待补** |

### 微信小程序（`assets/screenshots/`）

| 路径 | 内容 | 状态 |
|---|---|---|
| `微信小程序首页.jpg` | 首页（实时数据页签） | ✅ 已有 |
| `微信小程序温度管理.jpg` | 「温室配置」页签（目标温度 / 模式 / 电源 / ±1℃） | ✅ 已有 |
| `微信小程序启用的温室.jpg` | 启用的温室（勾选哪些温室装了加热器） | ⬜ **待补** |
| `微信小程序定时管理.jpg` | 定时设置 | ✅ 已有 |
| `微信小程序云端接入.jpg` | 云端接入 | ⬜ **待补** |
| `微信小程序模式回差.jpg` | 模式回差 | ⬜ **待补** |
| `微信小程序继电器调试.jpg` | 继电器调试 | ⬜ **待补** |
| `微信小程序设置.jpg` | 设置 | ⬜ **待补** |
| `微信小程序登录.jpg` | 登录 | ⬜ **待补** |

### 硬件与图纸

| 路径 | 内容 | 状态 |
|---|---|---|
| `assets/hardware/产品图.jpg` | 整机产品图（README 封面 + 3D 外壳一节都用它） | ✅ 已有 |
| `assets/hardware/硬件图.jpg` | 温控继电器 PCB 实物照片（PCB 设计一节） | ✅ 已有 |
| `assets/hardware/原理图.png` | 原理图设计 | ⬜ 待补 |
| `assets/hardware/PCB.png` | PCB 布线图 | ⬜ 待补 |
| `assets/hardware/3D外壳.png` | 3D 外壳设计图 | ⬜ 待补 |
| `assets/hardware/3D外壳预览.png` | 3D 外壳预览 | ⬜ 待补 |
| `assets/diagrams/系统架构图.png` | 软件分层架构图 | ⬜ 待补 |
| `assets/screenshots/OLED实拍.jpg` | OLED 屏幕特写（产品图里有，但太小，建议单独拍一张） | ⬜ 待补 |
| `assets/videos/视频封面.jpg` | 哔哩哔哩视频封面（README 概述里那个可点击的大图） | ⬜ 待补 |

## 在 README.md 里插入图片

从 `multi_zone_thermo/README.md` 出发，路径以 `docs/assets/` 开头：

```markdown
![OLED 实拍](docs/assets/screenshots/OLED实拍.jpg)
```

### 控制显示宽度

```html
<img src="docs/assets/screenshots/web实时数据.png" alt="网页主面板" width="230">
```

### 并排多图

```markdown
| 仪表盘 | 启用的温室 |
|---|---|
| <img src="docs/assets/screenshots/web实时数据.png" width="230"> | <img src="docs/assets/screenshots/web温室配置.png" width="230"> |
```

## 体积建议

| 类型 | 建议 |
|---|---|
| 界面截图 | PNG，宽度 750~1200px，单张 < 1MB |
| 实物照片 | JPG（质量 80~85），长边 ≤ 1600px，单张 < 1MB |
| 架构图 / 流程图 | PNG 或 SVG（保留 drawio / mermaid 源文件） |
