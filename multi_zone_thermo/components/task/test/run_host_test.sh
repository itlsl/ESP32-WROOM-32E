#!/usr/bin/env bash
# 任务判定层的主机端单元测试。
#
# task.c / arb.c 是纯逻辑（不碰硬件也不碰 FreeRTOS），所以能在主机上验：
# 尤其是「越界要拒绝而不是钳制」这类边界 —— 任务建错之后模型会在
# 几分钟后真的动继电器，硬件在环跑一次代价太大。
#
# 用法：components/task/test/run_host_test.sh
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"

OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

# 主机上没有 ESP-IDF 的 esp_err.h —— 造一个等价的替身
mkdir -p "$OUT/inc"
cat > "$OUT/inc/esp_err.h" <<'EOF'
#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
EOF

# 日志宏的替身：打印到 stderr（task.c 里那几条告警要看得见）
cat > "$OUT/inc/esp_log.h" <<'EOF'
#pragma once
#include <stdio.h>
#define ESP_LOGE(tag, fmt, ...) fprintf(stderr, "E (%s) " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) fprintf(stderr, "W (%s) " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) fprintf(stderr, "I (%s) " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) do { } while (0)
EOF

gcc -std=c11 -Wall -Wextra -O1 \
    -I"$OUT/inc" -I"$HERE/.." -I"$HERE/../include" \
    "$HERE/test_task.c" "$HERE/../task.c" "$HERE/../arb.c" \
    "$HERE/stub_store.c" "$HERE/stub_lock.c" \
    -o "$OUT/test_task"

"$OUT/test_task"
