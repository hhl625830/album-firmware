#!/usr/bin/env bash
#
# gate_calibration.sh — G-4 数值标定门禁（PRD §6.2「未标定的能力不许出现在用户面前」）
#
# 断言三件事，任一失败即 FAIL：
#   1. 轮播 15/60 分档只有运维脚本（backend/scripts/set_slideshow_tier.mjs），
#      **没有用户入口**（控制器 / wxml 里不许出现 slideshow_interval_ms）；
#   2. phash 去重**没有自动删除路径**（dedup/ 里不许写 deleted_at、不许 DELETE FROM、
#      不许 @Delete 路由）；
#   3. 「智能构图」开关**不存在**（后端与固件都搜不到）。
#
# 每条都打印命中数与证据路径 —— 只打印 PASS 的门禁等于没门禁（R-9）。

set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
TMPBASE="$(mktemp -d "${TMPDIR:-/tmp}/gate-g4.XXXXXX")"
FAILS=0

report() {
    local name="$1" hits="$2" evidence="$3" want="$4"
    local verdict="PASS"
    if [[ "$want" == "zero" && "$hits" -ne 0 ]]; then verdict="FAIL"; FAILS=$((FAILS + 1)); fi
    if [[ "$want" == "present" && "$hits" -eq 0 ]]; then verdict="FAIL"; FAILS=$((FAILS + 1)); fi
    printf '  %-56s hits=%-3s %-4s  %s\n' "$name" "$hits" "$verdict" "$evidence"
}

echo "G-4 数值标定门禁"
echo "  仓库: $ROOT"
echo ""

echo "── 1. 轮播分档无用户入口 ─────────────────────────────────────────────────"
OPS="$ROOT/backend/scripts/set_slideshow_tier.mjs"
if [[ -f "$OPS" ]]; then hits=1; else hits=0; fi
report "运维脚本存在" "$hits" "backend/scripts/set_slideshow_tier.mjs" "present"

hits=$(grep -rl "slideshow_interval_ms" "$ROOT/backend/src" --include="*.controller.ts" 2>/dev/null | grep -c . || true)
report "控制器不暴露 slideshow_interval_ms" "$hits" "backend/src/**/*.controller.ts" "zero"

hits=$(grep -rl "slideshow_interval_ms\|slideshow.*tier" "$ROOT" --include="*.wxml" 2>/dev/null | grep -c . || true)
report "wxml 无分档入口" "$hits" "**/*.wxml" "zero"

echo ""
echo "── 2. 去重无自动删除路径 ─────────────────────────────────────────────────"
hits=$(grep -rnE "SET[[:space:]]+deleted_at|DELETE[[:space:]]+FROM" "$ROOT/backend/src/dedup" 2>/dev/null | grep -c . || true)
report "dedup/ 无 deleted_at 写入 / DELETE FROM" "$hits" "backend/src/dedup/" "zero"

hits=$(grep -rn "@Delete" "$ROOT/backend/src/dedup" 2>/dev/null | grep -c . || true)
report "dedup/ 无 @Delete 路由" "$hits" "backend/src/dedup/" "zero"

echo ""
echo "── 3. 智能构图开关不存在 ─────────────────────────────────────────────────"
hits=$(grep -rliE "智能构图|smart[_ -]?compos|composition[_ -]?toggle" \
    "$ROOT/backend/src" "$ROOT/firmware/components" 2>/dev/null | grep -c . || true)
report "智能构图开关 0 命中" "$hits" "backend/src + firmware/components" "zero"

echo ""
echo "── 判定 ────────────────────────────────────────────────────────────────────"
printf '  失败检查数: %s\n' "$FAILS"
if [[ "$FAILS" -eq 0 ]]; then
    echo "  G-4 判定  : PASS（未标定能力仍然用户不可见）"
else
    echo "  G-4 判定  : FAIL"
fi

rm -rf "$TMPBASE"
[[ "$FAILS" -eq 0 ]]
