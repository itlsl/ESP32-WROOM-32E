---
name: build
description: 编译 ESP32 程序（idf.py build / all），产出 build/ 下的 bootloader、partition-table、app 三件套，并解读编译错误与分区表剩余空间。只编译不烧录。**只要是编译 ESP32 项目代码，就必须调用本技能，不要自己手敲 idf.py / export.sh / cmake / ninja。** Use when the ESP32 project needs to be compiled — 触发词：编译、编译一下、编译构建、build、build一下、构建、构建编译、重新编译、编译报错、编译失败、编译一下看看、程序太大、分区表满了、能不能编过、编一下。
---

# 编译 ESP32 程序

## ⛔ 强制入口：编译必须走本技能

**开发者说「编译 / 构建 / build / 编一下 / 编译一下」时，第一步就调用本技能。**

**禁止**自己手敲 `idf.py build` / `. ~/esp/esp-idf/export.sh` / `cmake` / `ninja` 去「试一下能不能编过」。
原因：

- `idf.py` 依赖 `IDF_PATH` 和 Python 虚拟环境，手敲 `. export.sh` 常漏掉 `idf.py` 的 PATH
  与 `IDF_PYTHON_ENV_PATH`，报错信息还比技能里的自检更晦涩。
- **分区表余量检查**是本技能的硬性输出（「小于 10% 必须告知开发者」是项目铁律），
  手敲 `idf.py build` 的人不会去看那行日志。
- `idf.py -C <项目根>` 才能保证编的是指定项目 —— 裸 `idf.py build` 编的是**当前目录**，
  而当前目录可能是 `/` 或别的项目。
- 编译报错有固定的解读方式（报错行 → 根因 → 修复方案），本技能已经固化。

## 适用场景

改动 `main/` 下的源码或组件后，把程序编译成固件。
本技能**只编译，不烧录**——烧录用 `/esp32:flash`。

## 铁律

1. **不假设 IDF 环境已激活**——每个命令前先自检 `IDF_PATH`
2. **一律用 `idf.py -C <项目根>`**，不依赖当前工作目录（当前目录可能是 `/` 或别的项目）
3. **不擅自改任何源码或配置**——编译报错只报告和解释，改不改由开发者决定
4. `build` 是 `all` 的别名，`idf.py build` 与 `idf.py all` 完全等价

## 编译环境自检

```bash
[ -n "$IDF_PATH" ] || . ~/esp/esp-idf/export.sh >/dev/null 2>&1
echo "IDF_PATH=$IDF_PATH"; which idf.py
```

若 `which idf.py` 仍为空，说明 ESP-IDF 未安装或路径不对，**停下告知开发者**，不要继续。

## 读取项目配置

项目根、串口端口等写在项目根的 `CLAUDE.local.md` 里（不入 git），**以它为准**：

```bash
# 从当前目录向上最多找 4 层，找不到用默认路径兜底
LOCAL_MD=$(for d in "$PWD" "$(dirname "$PWD")" "$(dirname "$(dirname "$PWD")")" \
                     "$(dirname "$(dirname "$(dirname "$PWD")")")"; do
    [ -f "$d/CLAUDE.local.md" ] && { echo "$d/CLAUDE.local.md"; break; }
done)
[ -z "$LOCAL_MD" ] && echo "提示：向上 4 层没找到 CLAUDE.local.md，请在项目根建一份（串口端口、活动项目都写在里面）"

ROOT=$(awk -F'`' '/^\| 项目根 \|/ {print $2; exit}' "$LOCAL_MD")
ESPPORT=$(awk -F'`' '/^\| 串口设备 \|/ {print $2; exit}' "$LOCAL_MD")
```

`ROOT` 为空或指向不存在的目录时，**向开发者问一次项目路径，并写回 `CLAUDE.local.md`**，
然后重跑上面的命令。

校验项目根是否合法（缺 `CMakeLists.txt` 或 `main/` 就不是 ESP-IDF 项目）：

```bash
ls "$ROOT/CMakeLists.txt" "$ROOT/main" >/dev/null 2>&1 \
  && echo "项目根合法: $ROOT" || echo "项目根非法: $ROOT"
```

## 编译

```bash
idf.py -C "$ROOT" build
```

`build` 会自动带上 CMake 配置（首次编译或 `CMakeLists.txt` 变更时重新生成 `build.ninja`），产物在 `$ROOT/build/`。

## 输出解读（必须执行）

### 1. 编译错误

编译失败时，从输出中提取**第一处** `error:` 行定位：

```
/path/to/main/hello_world_main.c:42:5: error: expected ';' before '}' token
```

汇报时要给出：文件路径、行号、错误原文，并说明是哪个源文件的问题。
不要把整篇编译日志贴给开发者，只给关键行。

### 2. 分区表空间检查（关键，容易被忽略）

成功编译时必然出现这一行：

```
hello_world.bin binary size 0x1ebe0 bytes. Smallest app partition is 0x100000 bytes. 0xe1420 bytes (88%) free.
```

含义：app 固件大小 / 最小 app 分区大小 / 剩余空间百分比。

| 剩余空间 | 结论 |
|---|---|
| ≥ 20% | ✅ 正常 |
| 10% ~ 20% | ⚠️ 偏紧，提醒开发者留意 |
| < 10% | ❌ 空间紧张，后续加功能会烧不下，**必须明确告知** |

### 3. 成功标志

```
Project build complete. To flash, run:
 idf.py flash
```

看到这句才算编译成功。

### 4. 产物核对

编译成功后确认三个产物都在：

```bash
ls -l "$ROOT/build/bootloader/bootloader.bin" \
      "$ROOT/build/partition_table/partition-table.bin" \
      "$ROOT/build/"*.bin
```

## 汇报格式（必须执行）

| 项 | 结果 |
|---|---|
| 项目根 | 路径 |
| 编译结果 | ✅成功 / ❌失败 |
| app 固件 | 文件名 + 大小 |
| 分区剩余 | `0x... bytes (N%) free` |
| 产物 | bootloader / partition-table / app 三件套是否齐全 |
| 错误 | 失败时给出 `file:line: error: ...` |

成功后提醒开发者：可以执行 `/esp32:flash` 烧录到板子。

## 注意事项

- **首次编译慢**（几分钟），不要因为慢就判定失败或中途打断
- 增量编译很快（几秒），改一行代码重编是常态
- 改了 `Kconfig` 选项或 `sdkconfig` 后建议 `idf.py fullclean` 再编译，避免旧缓存
- 编译**不需要串口**，板子没插也能编译
- 不要用 `idf.py build-system-targets` 当编译命令——它只列出 ninja 目标，不产出任何固件
