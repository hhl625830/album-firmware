#!/usr/bin/env bash
#
# gate_metrics_snapshot.sh — G-6 指标快照门禁（PRD §6.1 / §6.4）
#
# 五项指标，每项只允许三态：已测（**必须**带日期 + 样本量）/ 未测 / 不适用。
# 禁用词「良好 / 大致通过 / 基本可用 / 达到行业标准」一出现即 FAIL ——
# "看起来不错"不是数据，写进快照就是拿模糊话冒充实测。
#
# 当前快照五项全为「未测」→ 本门禁应 PASS（快照存在且诚实）。

set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
SNAPSHOT="$ROOT/docs/delivery/qa/v1.7/metrics-snapshot.md"

echo "G-6 指标快照门禁"
echo "  快照: $SNAPSHOT"
echo ""

if [[ ! -f "$SNAPSHOT" ]]; then
    echo "  FAIL: 快照文件不存在（无快照 = 未执行）"
    exit 1
fi

BANNED=$(grep -nE "良好|大致通过|基本可用|达到行业标准" "$SNAPSHOT" 2>/dev/null | grep -c . || true)
if [[ ! "$BANNED" =~ ^[0-9]+$ ]]; then BANNED=0; fi
printf '  禁用词命中: %s（证据: %s）\n' "$BANNED" "$SNAPSHOT"

FAILS=0
if [[ "$BANNED" -gt 0 ]]; then
    FAILS=$((FAILS + 1))
    grep -nE "良好|大致通过|基本可用|达到行业标准" "$SNAPSHOT" | head -5
fi

echo ""
printf '  %-4s %-26s %-10s %s\n' "行" "指标" "状态" "判定"
for n in 1 2 3 4 5; do
    line=$(grep -E "^\| ${n} \|" "$SNAPSHOT" | head -1)
    if [[ -z "$line" ]]; then
        printf '  %-4s %-26s %-10s %s\n' "$n" "（缺行）" "—" "FAIL"
        FAILS=$((FAILS + 1))
        continue
    fi
    state=$(printf '%s' "$line" | awk -F'|' '{gsub(/^ +| +$/, "", $4); print $4}')
    metric=$(printf '%s' "$line" | awk -F'|' '{gsub(/^ +| +$/, "", $3); print $3}')
    datecell=$(printf '%s' "$line" | awk -F'|' '{gsub(/^ +| +$/, "", $6); print $6}')
    samplecell=$(printf '%s' "$line" | awk -F'|' '{gsub(/^ +| +$/, "", $7); print $7}')

    verdict="PASS"
    case "$state" in
        未测|不适用) ;;
        已测)
            if [[ "$datecell" == "—" || -z "$datecell" || "$samplecell" == "—" || -z "$samplecell" ]]; then
                verdict="FAIL"
            fi
            ;;
        *) verdict="FAIL" ;;
    esac
    if [[ "$verdict" == "FAIL" ]]; then FAILS=$((FAILS + 1)); fi
    printf '  %-4s %-26s %-10s %s\n' "$n" "$metric" "$state" "$verdict"
done

echo ""
echo "── 判定 ────────────────────────────────────────────────────────────────────"
printf '  失败断言数: %s\n' "$FAILS"
if [[ "$FAILS" -eq 0 ]]; then
    echo "  G-6 判定  : PASS（五项三态齐全，未测就是未测）"
else
    echo "  G-6 判定  : FAIL"
fi

[[ "$FAILS" -eq 0 ]]
