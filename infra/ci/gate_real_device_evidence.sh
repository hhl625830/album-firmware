#!/usr/bin/env bash
#
# gate_real_device_evidence.sh — G-3 真机验收协议（PRD §6.3）
#
# 6 个场景 × 3 次取样 = **18 份证据**。缺一份即 FAIL；证据时间戳必须晚于
# 最近一次 `backend/src` 或 `firmware/components` 的改动，否则判"证据过期"。
#
# **本脚本绝不生成证据**。现在仓库里一份真机证据都没有 → 如实 FAIL。
# 命名规范见 docs/delivery/qa/v1.7/README.md。
#
# macOS bash 3.2 兼容：不使用关联数组；所有计数走文件 + grep -c。

set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
EVIDENCE_DIR="${EVIDENCE_DIR:-$ROOT/docs/delivery/qa/v1.7/evidence}"
TMPBASE="$(mktemp -d "${TMPDIR:-/tmp}/gate-g3.XXXXXX")"
DETAIL="$TMPBASE/detail.txt"
: >"$DETAIL"

SCENES="S1 S2 S3 S4 S5 S6"
SAMPLES="01 02 03"
EXPECTED=18

echo "G-3 真机验收证据门禁"
echo "  证据目录: $EVIDENCE_DIR"
echo "  要求     : 6 场景 × 3 取样 = $EXPECTED 份，且晚于最近代码改动"
echo ""

FOUND=0
MISSING=0
STALE=0
INVALID=0

for scene in $SCENES; do
    for sample in $SAMPLES; do
        id="${scene}-${sample}"
        if [[ ! -d "$EVIDENCE_DIR" ]]; then
            printf '  %-6s MISSING（证据目录不存在）\n' "$id" >>"$DETAIL"
            MISSING=$((MISSING + 1))
            continue
        fi
        files=$(ls "$EVIDENCE_DIR"/${id}-* 2>/dev/null)
        count=$(printf '%s\n' "$files" | grep -c . || true)
        if [[ ! "$count" =~ ^[0-9]+$ ]]; then count=0; fi
        if [[ "$count" -lt 1 ]]; then
            printf '  %-6s MISSING（期望 %s-YYYYMMDDTHHMMSSZ.<ext>）\n' "$id" "$id" >>"$DETAIL"
            MISSING=$((MISSING + 1))
            continue
        fi

        FOUND=$((FOUND + 1))
        first=$(printf '%s\n' "$files" | grep . | head -1)
        base=$(basename "$first")
        stamp=$(printf '%s' "$base" | sed -E "s/^${scene}-${sample}-([0-9]{8}T[0-9]{6})Z.*/\1/")
        if [[ "$stamp" == "$base" || ${#stamp} -ne 15 ]]; then
            printf '  %-6s INVALID（文件名没有合法时间戳）: %s\n' "$id" "$base" >>"$DETAIL"
            INVALID=$((INVALID + 1))
            continue
        fi

        y="${stamp:0:4}"
        mo="${stamp:4:2}"
        d="${stamp:6:2}"
        h="${stamp:9:2}"
        mi="${stamp:11:2}"
        s="${stamp:13:2}"
        touch -t "${y}${mo}${d}${h}${mi}.${s}" "$TMPBASE/stamp" 2>/dev/null || {
            printf '  %-6s INVALID（时间戳不可解析）: %s\n' "$id" "$stamp" >>"$DETAIL"
            INVALID=$((INVALID + 1))
            continue
        }

        newer=0
        for src in "$ROOT/backend/src" "$ROOT/firmware/components"; do
            if [[ -d "$src" ]]; then
                n=$(find "$src" -type f -newer "$TMPBASE/stamp" 2>/dev/null | wc -l | tr -d ' ')
                newer=$((newer + n))
            fi
        done
        if [[ "$newer" -gt 0 ]]; then
            printf '  %-6s STALE（比 %s 更新的源文件 %s 个）\n' "$id" "$stamp" "$newer" >>"$DETAIL"
            STALE=$((STALE + 1))
        else
            printf '  %-6s OK（%s，文件 %s）\n' "$id" "$stamp" "$base" >>"$DETAIL"
        fi
    done
done

cat "$DETAIL"

echo ""
echo "── 判定 ────────────────────────────────────────────────────────────────────"
printf '  期望证据     : %s\n' "$EXPECTED"
printf '  找到         : %s\n' "$FOUND"
printf '  缺失 / 过期 / 非法时间戳: %s / %s / %s\n' "$MISSING" "$STALE" "$INVALID"
printf '  失败断言数   : %s\n' "$((MISSING + STALE + INVALID))"
printf '  证据路径     : %s\n' "$EVIDENCE_DIR"

EXIT_CODE=0
if [[ "$MISSING" -gt 0 || "$STALE" -gt 0 || "$INVALID" -gt 0 || "$FOUND" -ne "$EXPECTED" ]]; then
    EXIT_CODE=1
    echo "  G-3 判定    : FAIL（无证据 = 未验收，不用代码'看起来接好了'替代）"
else
    echo "  G-3 判定    : PASS"
fi

rm -rf "$TMPBASE"
exit "$EXIT_CODE"
