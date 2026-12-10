#!/usr/bin/env bash
#
# 产线预置：按台账 CSV 把「设备编号 + 阿里云三元组」写进设备的 NVS 分区。
#
# 用法：
#   ./provision.sh -f devices.csv -n 01             # 烧编号 01 那一台
#   ./provision.sh -f devices.csv -n 01 -p /dev/ttyUSB1
#
# 选项：
#   -f <文件>   台账 CSV（必填）
#   -n <编号>   只烧这一台（必填）
#   -p <串口>   串口设备，默认取 $ESPPORT，再默认 /dev/ttyUSB0
#   -h          显示帮助
#
# 一次只烧一台：烧完换板子再跑下一条命令，编号跟着命令走，不容易搞错是哪台。
#
# 台账 CSV（表头行可写中文，脚本靠「第一列不是纯数字」识别表头）：
#
#   编号,ProductKey,DeviceName,DeviceSecret
#   01,k26mfdknpS0,SmartHub6,REDACTED_DEVICE_SECRET_01
#   02,k26mfdknpS0,SmartHub7,xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
#
# ⚠️ 用 WPS / Excel 填表时，**编号列和 DeviceSecret 列必须设成「文本」格式**：
#    否则 01 会变成 1（前导零丢了，热点名与机壳标签对不上），
#    全数字的 DeviceSecret 会变成科学计数法（密钥直接废掉）。
#    被改坏的行脚本会当场拒绝，不会写进设备。
#
# ⚠️ 每次烧录都会覆盖**整个** NVS 分区：WiFi 凭据、定时任务、目标温度等全部清掉。
#    只用于新板子，或确实需要重置身份的板子。
#
# ⚠️ 三元组是密钥：带真实三元组的台账不要提交进 git
#    （.gitignore 已挡住 tools/production/*.csv，只放行 device_template.csv）。

set -uo pipefail

die() {
    echo "错误：$*" >&2
    exit 1
}

trim() {
    local s="$1"
    s="${s%$'\r'}"                                   # WPS 保存的 CRLF 换行
    s="${s#"${s%%[![:space:]]*}"}"                   # 去前导空白
    s="${s%"${s##*[![:space:]]}"}"                   # 去尾随空白
    printf '%s' "$s"
}

usage() {
    cat <<'EOF'
用法：
  ./provision.sh -f devices.csv -n 01             # 烧编号 01 那一台
  ./provision.sh -f devices.csv -n 01 -p /dev/ttyUSB1

选项：
  -f <文件>   台账 CSV（必填）
  -n <编号>   只烧这一台（必填）
  -p <串口>   串口设备，默认取 $ESPPORT，再默认 /dev/ttyUSB0
  -h          显示本帮助
EOF
}

CSV=""
ONLY_NUM=""
PORT_ARG=""

while getopts ":f:n:p:h" opt; do
    case "$opt" in
        f) CSV="$OPTARG" ;;
        n) ONLY_NUM="$OPTARG" ;;
        p) PORT_ARG="$OPTARG" ;;
        h) usage; exit 0 ;;
        :) die "选项 -$OPTARG 缺参数（用 -h 看用法）" ;;
        *) die "未知选项 -$OPTARG（用 -h 看用法）" ;;
    esac
done
shift $((OPTIND - 1))

[[ $# -eq 0 ]] || die "多余的参数：$*（用 -h 看用法）"
[[ -n "$CSV" ]] || die "必须用 -f 指定台账 CSV（用 -h 看用法）"
[[ -f "$CSV" ]] || die "找不到台账文件：$CSV"
[[ -n "$ONLY_NUM" ]] || die "必须用 -n 指定要烧的设备编号（用 -h 看用法）"
[[ "$ONLY_NUM" =~ ^[0-9]{1,8}$ ]] || die "编号「$ONLY_NUM」要 1~8 位纯数字"

# ---- 环境：esptool 与 esp_idf_nvs_partition_gen 都来自 ESP-IDF ----
[[ -n "${IDF_PATH:-}" ]] || . "$HOME/esp/esp-idf/export.sh" >/dev/null 2>&1
command -v python >/dev/null || die "找不到 python，先激活 ESP-IDF 环境：. ~/esp/esp-idf/export.sh"

# ---- NVS 分区的偏移与大小从 partitions.csv 读：以后改分区表不用改脚本 ----
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
NVS_LINE="$(grep -E '^[[:space:]]*nvs,' "$ROOT/partitions.csv" | head -1)"
[[ -n "$NVS_LINE" ]] || die "在 $ROOT/partitions.csv 里找不到 nvs 分区"

NVS_OFFSET="$(awk -F',' '{gsub(/[ \t]/, "", $4); print $4}' <<<"$NVS_LINE")"
NVS_SIZE_HEX="$(awk -F',' '{gsub(/[ \t]/, "", $5); print $5}' <<<"$NVS_LINE")"
NVS_SIZE="$((NVS_SIZE_HEX))"     # 工具要的是十进制字节数

PORT="${PORT_ARG:-${ESPPORT:-/dev/ttyUSB0}}"

# ---- 读台账，找出编号等于 -n 的那一行 ----
declare -a BAD=()
NUM_FOUND=""
PK_FOUND=""
DN_FOUND=""
DS_FOUND=""

LINENO_=0
while IFS=, read -r c1 c2 c3 c4 _ || [[ -n "${c1:-}" ]]; do
    LINENO_=$((LINENO_ + 1))
    num="$(trim "${c1:-}")"
    pk="$(trim "${c2:-}")"
    dn="$(trim "${c3:-}")"
    ds="$(trim "${c4:-}")"

    [[ -z "$num" ]] && continue                      # 空行
    [[ "$num" == \#* ]] && continue                  # 注释行
    [[ "$num" =~ ^[0-9]+$ ]] || continue             # 表头（第一列不是纯数字）

    # 与固件里的规则保持一致：不合规的宁可不烧
    problem=""
    [[ "$num" =~ ^[0-9]{1,8}$ ]]            || problem="编号要 1~8 位纯数字"
    [[ ${#pk} -ge 1 && ${#pk} -le 32 ]]     || problem="${problem:+$problem；}ProductKey 要 1~32 字节"
    [[ ${#dn} -ge 1 && ${#dn} -le 32 ]]     || problem="${problem:+$problem；}DeviceName 要 1~32 字节"
    [[ "$ds" =~ ^[0-9a-fA-F]{32}$ ]]        || problem="${problem:+$problem；}DeviceSecret 要 32 位十六进制"

    if [[ -n "$problem" ]]; then
        BAD+=("第 $LINENO_ 行（编号 $num）：$problem")
        continue
    fi

    [[ "$num" == "$ONLY_NUM" ]] || continue

    # 编号重复会让「哪台是哪台」彻底乱掉，宁可不烧
    [[ -z "$NUM_FOUND" ]] || die "台账里编号 $ONLY_NUM 出现了不止一次，先修台账"

    NUM_FOUND="$num"
    PK_FOUND="$pk"
    DN_FOUND="$dn"
    DS_FOUND="$ds"
done < "$CSV"

if [[ ${#BAD[@]} -gt 0 ]]; then
    echo "台账里有不合规的行，已跳过：" >&2
    printf '  %s\n' "${BAD[@]}" >&2
fi

[[ -n "$NUM_FOUND" ]] || die "台账里没有编号为 $ONLY_NUM 的合规行"

echo
echo "=== 烧编号 $NUM_FOUND（$PK_FOUND / $DN_FOUND）==="

# ---- 生成 NVS 镜像 ----
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/device.csv" <<EOF
key,type,encoding,value
mzt_dev,namespace,,
num,data,string,$NUM_FOUND
mzt_aliyun,namespace,,
pk,data,string,$PK_FOUND
dn,data,string,$DN_FOUND
ds,data,string,$DS_FOUND
EOF

python -m esp_idf_nvs_partition_gen generate "$TMP/device.csv" "$TMP/nvs.bin" "$NVS_SIZE" \
    || die "生成 NVS 镜像失败"

# ---- 写进 flash ----
python -m esptool --chip esp32 --port "$PORT" \
    write-flash --flash-size 16MB "$NVS_OFFSET" "$TMP/nvs.bin" \
    || die "写入 NVS 分区失败（板子没插好？进下载模式了吗？）"

cat <<EOF

✓ 编号 $NUM_FOUND 完成
  热点名        multi-zone-thermo-$NUM_FOUND
  屏幕右上角    #$NUM_FOUND

设备已自动复位。用 /esp32:monitor 看启动日志确认：
  「设备编号 $NUM_FOUND，热点名 multi-zone-thermo-$NUM_FOUND」

注意：NVS 被整块覆盖，WiFi 凭据已清空，设备重启后会开配网热点，
需要重新配一次 WiFi。
EOF
