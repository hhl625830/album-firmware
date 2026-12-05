#!/usr/bin/env bash
# dev_up.sh — 一条命令把「手机能连上的本地后端」拉起来。
#
# 解决的老问题（已反复踩过）：
#   1) Mac 的局域网 IP 会变（DHCP 换租约、切换网卡），而小程序的
#      DEV_LAN_CANDIDATES 与后端 .env 的 PUBLIC_BASE 是写死的 → 报
#      BACKEND_UNREACHABLE，试的还是过期地址。
#   2) 后端没起（8000 无监听），现象与 1) 完全一样，容易互相误判。
#
# 本脚本做三件事：
#   ① 用路由默认出口接口取「真实」IP（不猜 en0/en1）；
#   ② 把该 IP 写进后端 .env 的 PUBLIC_BASE 和小程序候选表；
#   ③ 若 8000 没在监听就启动后端，并等到 /healthz 返回 200 才报成功。
#
# 用法：
#   bash scripts/dev_up.sh              # 自动同步 IP + 启动后端
#   bash scripts/dev_up.sh --no-sync    # 只启动后端，不动 IP 配置
#   MP_DIR=/path/to/album bash scripts/dev_up.sh
set -u

BACKEND_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../backend" && pwd)"
MP_DIR="${MP_DIR:-/Users/huhonglin/Documents/PapillonLumi/wechat_miniprogram/miniprogram/album}"
CONST_FILE="$MP_DIR/utils/constants.js"
PORT="${PORT:-8000}"
SYNC=1
[ "${1:-}" = "--no-sync" ] && SYNC=0

# ---- ① 真实出口 IP ----
IFACE="$(route -n get default 2>/dev/null | awk '/interface:/{print $2}')"
if [ -z "${IFACE:-}" ]; then
  echo "✗ 拿不到默认路由接口，网络是否已断开？" >&2
  exit 1
fi
IP="$(ipconfig getifaddr "$IFACE" 2>/dev/null)"
if [ -z "${IP:-}" ]; then
  echo "✗ 接口 $IFACE 没有 IPv4 地址" >&2
  exit 1
fi
BASE="http://$IP:$PORT"
echo "① 出口接口=$IFACE  局域网地址=$IP  后端基址=$BASE"

# ---- ② 同步两处写死的地址 ----
if [ "$SYNC" = "1" ]; then
  if [ -f "$BACKEND_DIR/.env" ]; then
    if grep -q '^PUBLIC_BASE=' "$BACKEND_DIR/.env"; then
      /usr/bin/sed -i '' "s|^PUBLIC_BASE=.*|PUBLIC_BASE=$BASE|" "$BACKEND_DIR/.env"
    else
      printf '\nPUBLIC_BASE=%s\n' "$BASE" >> "$BACKEND_DIR/.env"
    fi
    echo "② backend/.env  PUBLIC_BASE=$BASE"
  else
    echo "② 跳过 backend/.env（文件不存在，可能是干净的 checkout）"
  fi

  if [ -f "$CONST_FILE" ]; then
    python3 - "$CONST_FILE" "$BASE" <<'PY'
import re, sys
path, base = sys.argv[1], sys.argv[2]
src = open(path, encoding='utf-8').read()
new, n = re.subn(r"const DEV_LAN_CANDIDATES = \[[^\]]*\]",
                 "const DEV_LAN_CANDIDATES = ['%s']" % base, src)
if n == 0:
    sys.exit('常量表未找到，未修改')
open(path, 'w', encoding='utf-8').write(new)
print('② 小程序候选表 DEV_LAN_CANDIDATES = [%r]' % base)
PY
    [ $? -eq 0 ] || echo "   ⚠ 小程序候选表未同步，请手动确认 $CONST_FILE" >&2
  else
    echo "② 跳过小程序候选表（$CONST_FILE 不存在，可用 MP_DIR= 指定）" >&2
  fi
else
  echo "② --no-sync：不改任何地址配置"
fi

# ---- ③ 启动后端并等它真的健康 ----
if lsof -nP -iTCP:"$PORT" -sTCP:LISTEN >/dev/null 2>&1; then
  echo "③ $PORT 已在监听，复用现有进程"
else
  echo "③ 启动后端：cd backend && npm run dev"
  mkdir -p /tmp/album-backend
  nohup bash -c "cd '$BACKEND_DIR' && npm run dev" > /tmp/album-backend/dev.log 2>&1 &
  echo "   日志：/tmp/album-backend/dev.log"
fi

for i in $(seq 1 60); do
  code="$(curl -sS -m 2 -o /dev/null -w '%{http_code}' "$BASE/healthz" 2>/dev/null)"
  if [ "$code" = "200" ]; then
    echo "✓ 就绪（${i}s）：$BASE/healthz -> HTTP 200"
    echo ""
    echo "手机侧前提：与 Mac 同一 Wi-Fi；真机调试勾选「不校验合法域名」。"
    exit 0
  fi
  sleep 1
done

echo "✗ 60s 内 /healthz 未返回 200，请看 /tmp/album-backend/dev.log" >&2
exit 1
