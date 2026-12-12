#!/usr/bin/env bash
#
# gate_copy_consistency.sh — G-7 用户可见文案一致性（PRD §5.2 第 5 行 / G-7）
#
# 扫两类"用户可见文案"：**wxml + JS 文案表**；不扫注释与文档。
#   - 同一句里同时出现「已受理」与「已显示」→ FAIL（受理 ≠ 已显示）；
#   - 任何用户可见文案出现「已删除」→ FAIL（软删还在保留期，提前宣称就是说谎）。
#
# `COPY_SRC` 缺省时输出 **SKIP（不是 PASS）并 exit 3**：小程序不在这个仓库里，
# 没有副本可扫时门禁没有资格说"文案一致"。gate_all.sh 必须把 SKIP 与 PASS 分开记账。
#
# 用法：COPY_SRC=/path/to/wechat_miniprogram/miniprogram/album bash infra/ci/gate_copy_consistency.sh

set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"

if [[ -z "${COPY_SRC:-}" ]]; then
    echo "G-7 文案一致性门禁"
    echo "  SKIP: 未设置 COPY_SRC（小程序相册目录在另一个仓库；SKIP ≠ PASS）"
    echo "  失败断言数: 0（未执行，不计入通过）"
    echo "  G-7 判定  : SKIP"
    exit 3
fi

if [[ ! -d "$COPY_SRC" ]]; then
    echo "G-7 文案一致性门禁"
    echo "  FAIL: COPY_SRC 不是目录：$COPY_SRC"
    exit 1
fi

TMPBASE="$(mktemp -d "${TMPDIR:-/tmp}/gate-g7.XXXXXX")"
MIXED="$TMPBASE/mixed.txt"
EARLY="$TMPBASE/early.txt"
: >"$MIXED"
: >"$EARLY"
SCANNED=0

echo "G-7 文案一致性门禁"
echo "  扫描目录: $COPY_SRC"
echo "  范围     : *.wxml + *.js（去注释），不扫文档/测试"
echo ""

FILES=$(find "$COPY_SRC" -type f \( -name '*.wxml' -o -name '*.js' \) \
    -not -path '*/node_modules/*' -not -path '*/test/*' 2>/dev/null | sort)

while IFS= read -r file; do
    [[ -z "$file" ]] && continue
    SCANNED=$((SCANNED + 1))
    rel="${file#$COPY_SRC/}"

    # wxml 注释 <!-- --> 与 JS //、/* */ 都剥掉，避免历史注释把门禁打红
    awk '
      /\<!--/ { incomment=1 }
      incomment { if (/\-\->_/) incomment=0; next }
      /\/\/|^\s*\*/ { next }
      /\/\*/ { inblock=1 }
      inblock { if (/\*\//) inblock=0; next }
      { print }
    ' "$file" >"$TMPBASE/clean"

    grep -nE "已受理.*已显示|已显示.*已受理" "$TMPBASE/clean" 2>/dev/null | \
        sed "s|^|$rel:|" >>"$MIXED"
    grep -n "已删除" "$TMPBASE/clean" 2>/dev/null | \
        sed "s|^|$rel:|" >>"$EARLY"
done <<EOF
$FILES
EOF

MIXED_N=$(grep -c . "$MIXED" || true)
EARLY_N=$(grep -c . "$EARLY" || true)
if [[ ! "$MIXED_N" =~ ^[0-9]+$ ]]; then MIXED_N=0; fi
if [[ ! "$EARLY_N" =~ ^[0-9]+$ ]]; then EARLY_N=0; fi

if [[ "$MIXED_N" -gt 0 ]]; then
    echo "  ✗ 受理/显示混用 $MIXED_N 处："
    head -10 "$MIXED" | sed 's/^/      /'
fi
if [[ "$EARLY_N" -gt 0 ]]; then
    echo "  ✗ 提前宣称「已删除」$EARLY_N 处："
    head -10 "$EARLY" | sed 's/^/      /'
fi

echo ""
echo "── 判定 ────────────────────────────────────────────────────────────────────"
printf '  扫描文件数  : %s\n' "$SCANNED"
printf '  混用命中    : %s\n' "$MIXED_N"
printf '  提前删除命中: %s\n' "$EARLY_N"
printf '  证据路径    : %s\n' "$COPY_SRC"

FAILS=$((MIXED_N + EARLY_N))
if [[ "$SCANNED" -eq 0 ]]; then FAILS=$((FAILS + 1)); echo "  ✗ 一个文件都没扫到（路径是否正确？）"; fi
printf '  失败断言数  : %s\n' "$FAILS"

if [[ "$FAILS" -eq 0 ]]; then
    echo "  G-7 判定    : PASS"
else
    echo "  G-7 判定    : FAIL"
fi

rm -rf "$TMPBASE"
[[ "$FAILS" -eq 0 ]]
