#!/usr/bin/env bash
# 抓齐 6 家厂家的**中间 CA**（叶证书的直接签发者）到 certs/ 目录。
#
# 为什么是中间 CA 而不是根证书：设备端只钉叶证书的直接签发者，
# mbedTLS 验到信任锚就收尾，不再往根上追（原因见 llm.c 的注释）。
#
# 为什么需要这个脚本：certs/*.pem 被 .gitignore 排除（任何形态的证书/私钥都不该进仓库），
# 所以换机器、重新 clone 之后要重新抓一遍，否则编译不过（CMake 找不到 EMBED_FILES）。
#
# 用法：bash certs/fetch_certs.sh
# 前提：本机能直连这几个域名（openssl s_client 能握手）。
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"

# 主机名 → 输出文件。中间 CA 取服务端发来的链里的**第二张**（第一张是叶证书）。
fetch() {
  local host="$1" out="$2"
  printf '抓 %-28s → %s ... ' "$host" "$out"
  # 取服务端发来的链里的**第二张**（第一张是叶证书），到 END CERTIFICATE 为止
  # —— 别把 openssl 打印在 PEM 后面那段链摘要也吸进来。
  timeout 20 openssl s_client -showcerts -connect "${host}:443" -servername "$host" </dev/null 2>/dev/null |
    awk '/-----BEGIN CERTIFICATE-----/ { c++ }
         c == 2 { print }
         c == 2 && /-----END CERTIFICATE-----/ { exit }' > "$here/$out"
  local subject
  subject="$(openssl x509 -in "$here/$out" -noout -subject | sed 's/^subject=//')"
  echo "$subject"
}

# MiniMax（国内站；国际站 api.minimax.io 是同一张 DNSPod 证书）
fetch api.minimax.cn minimax_ca.pem
# DeepSeek
fetch api.deepseek.com deepseek_ca.pem
# 智谱 GLM
fetch open.bigmodel.cn wotrus_dv_ca.pem
# Kimi —— 与豆包（火山方舟 ark.*.volces.com）共用同一张 RapidSSL 中间 CA，一张就够
fetch api.moonshot.cn digicert_rapidssl_ca.pem
# 千问 DashScope
fetch dashscope.aliyuncs.com globalsign_gcc_r46_ca.pem

echo
echo '抓完了。核对一下有效期（notAfter）—— 快过期了就重抓一次。'
for f in "$here"/*.pem; do
  printf '%-28s %s\n' "$(basename "$f")" "$(openssl x509 -in "$f" -noout -enddate | sed 's/^notAfter=//')"
done
