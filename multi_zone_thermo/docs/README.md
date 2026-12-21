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
        └── gifs/                 README 内嵌短动图（可选）
```

## 文件命名

英文小写 + 短横线，见名知意：

| 目录 | 命名示例 |
|---|---|
| `assets/screenshots/` | `仪表盘.png`、`温区配置.png`、`模式回差.png`、`定时设置.png`、`继电器调试.png`、`OTA升级.png`、`配网页.png`、`登录.png`、`设置.png`、`OLED实拍.jpg`、`小程序-首页.png`、`小程序-温区.png`、`小程序-定时.png` |
| `assets/diagrams/` | `系统架构图.png`、`控制流程图.png`、`ota流程图.png` |
| `assets/hardware/` | `产品图.jpg`、`原理图.png`、`PCB.png`、`电路板.jpg`、`3D外壳.png`、`3D外壳预览.png` |
| `assets/gifs/` | `demo.gif` |

> README 里已用中文名占位（`仪表盘.png`、`系统架构图.png` 等），
> 截图补齐时**按 README 里写的名字存**即可，命名规则保持全项目一致。

## 待补素材清单

README 里引用但当前还没有的文件，按需补齐：

| 路径 | 内容 |
|---|---|
| `assets/hardware/产品图.jpg` | 整机产品图（封面） |
| `assets/hardware/原理图.png` | 原理图设计 |
| `assets/hardware/PCB.png` | PCB 设计 |
| `assets/hardware/电路板.jpg` | 电路板实物照片 |
| `assets/hardware/3D外壳.png` | 3D 外壳设计图 |
| `assets/hardware/3D外壳预览.png` | 3D 外壳预览 |
| `assets/screenshots/仪表盘.png` | 网页主面板 |
| `assets/screenshots/温区配置.png` | `/zones` 页 |
| `assets/screenshots/模式回差.png` | `/hyst` 页 |
| `assets/screenshots/定时设置.png` | `/timer` 页 |
| `assets/screenshots/继电器调试.png` | `/debug` 页 |
| `assets/screenshots/OTA升级.png` | `/ota` 页 |
| `assets/screenshots/配网页.png` | `/setup` 页 |
| `assets/screenshots/登录.png` | `/login` 页 |
| `assets/screenshots/设置.png` | `/settings` 页 |
| `assets/screenshots/OLED实拍.jpg` | OLED 屏幕实拍 |
| `assets/screenshots/小程序-首页.png` | 微信小程序首页 |
| `assets/screenshots/小程序-温区.png` | 微信小程序温区管理页 |
| `assets/screenshots/小程序-定时.png` | 微信小程序定时设置页 |
| `assets/diagrams/系统架构图.png` | 软件分层架构图 |

## 在 README.md 里插入图片

从 `multi_zone_thermo/README.md` 出发，路径以 `docs/assets/` 开头：

```markdown
![OLED 实拍](docs/assets/screenshots/OLED实拍.jpg)
```

### 控制显示宽度

```html
<img src="docs/assets/screenshots/仪表盘.png" alt="网页主面板" width="230">
```

### 并排多图

```markdown
| 仪表盘 | 温区配置 |
|---|---|
| <img src="docs/assets/screenshots/仪表盘.png" width="230"> | <img src="docs/assets/screenshots/温区配置.png" width="230"> |
```

## 体积建议

| 类型 | 建议 |
|---|---|
| 界面截图 | PNG，宽度 750~1200px，单张 < 1MB |
| 实物照片 | JPG（质量 80~85），长边 ≤ 1600px，单张 < 1MB |
| 架构图 / 流程图 | PNG 或 SVG（保留 drawio / mermaid 源文件） |
