#!/usr/bin/env bash
#
# gate_all.sh — V1.7 发版门禁总编排（G-1 ~ G-7）
#
# 输出**恰好 7 行**判定表，每行含脚本、判定（PASS/FAIL/未执行/SKIP）与证据路径。
# 任一 FAIL 或「未执行」→ exit 1；SKIP 也**不算 PASS**（G-7 无 COPY_SRC 时 exit 3）。
# 脚本只汇总真实结果，不替任何门禁"补票"（R-9）。
#
# macOS bash 3.2 兼容：不使用关联数组；7 个判定用空格分隔的串按下标取。

set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
TMPBASE="$(mktemp -d "${TMPDIR:-/tmp}/gate-all.XXXXXX")"
mkdir -p "$TMPBASE/logs"

IDS="G-1 G-2 G-3 G-4 G-5 G-6 G-7"
NAMES="跨户隔离 零回归 真机协议 数值标定 隐私口径 指标快照 文案一致"
EVIDENCE=(
  "infra/ci/gate_cross_household.sh"
  "backend npm test + infra/ci/check_fw_*.sh"
  "infra/ci/gate_real_device_evidence.sh"
  "infra/ci/gate_calibration.sh"
  "backend/test/place-privacy-e2e.mjs"
  "infra/ci/gate_metrics_snapshot.sh"
  "infra/ci/gate_copy_consistency.sh"
)
VERDICTS=""

echo "V1.7 发版门禁总判定"
echo "  仓库: $ROOT"
echo "  注意: SKIP ≠ PASS；未执行 ≠ PASS"
echo ""

run_and_record() {
    # bash 3.2 + set -u：同一个 local 语句里引用刚声明的变量会被当成未绑定，必须分两行
    local id="$1"
    local script="$2"
    local log="$TMPBASE/logs/$id.log"
    shift 2
    "$@" >"$log" 2>&1
    local code=$?
    local verdict
    if [[ $code -eq 0 ]]; then verdict="PASS"
    elif [[ $code -eq 3 ]]; then verdict="SKIP"
    else verdict="FAIL"; fi
    VERDICTS="$VERDICTS $verdict"
    printf '  [%s] %s ... exit=%s 日志=%s\n' "$id" "$script" "$code" "$log"
    echo "    --- 末 3 行 ---" >>"$log"
    tail -3 "$log" >"$TMPBASE/last3" 2>/dev/null || true
    sed 's/^/    /' "$TMPBASE/last3" >>"$log" 2>/dev/null || true
}

# ---------------------------------------------------------------- G-1
run_and_record G-1 "gate_cross_household.sh" \
    bash "$ROOT/infra/ci/gate_cross_household.sh" "$ROOT"

# ---------------------------------------------------------------- G-2
(
    cd "$ROOT/backend" && npm test
) >"$TMPBASE/logs/G-2-backend.log" 2>&1
backend_code=$?
fw_code=0
for script in check_fw_layering.sh check_fw_host.sh check_fw_rt.sh; do
    ( cd "$ROOT" && bash "infra/ci/$script" ) >>"$TMPBASE/logs/G-2-firmware.log" 2>&1
    rc=$?
    if [[ $rc -ne 0 ]]; then fw_code=1; fi
done
mini_code=0
mini_skipped=0
if [[ -n "${MINIPROGRAM_ALBUM_DIR:-}" && -d "${MINIPROGRAM_ALBUM_DIR:-/nonexistent}" ]]; then
    ( cd "$MINIPROGRAM_ALBUM_DIR" && node --test test/*.test.js ) \
        >>"$TMPBASE/logs/G-2-miniprogram.log" 2>&1
    mini_code=$?
else
    mini_skipped=1
    echo "小程序测试未接入：设置 MINIPROGRAM_ALBUM_DIR 指向相册目录（SKIP ≠ PASS）" \
        >>"$TMPBASE/logs/G-2-miniprogram.log" 2>&1
fi
G2_LOG="$TMPBASE/logs/G-2-backend.log + G-2-firmware.log + G-2-miniprogram.log"
if [[ $backend_code -ne 0 || $fw_code -ne 0 || $mini_code -ne 0 ]]; then
    VERDICTS="$VERDICTS FAIL"
elif [[ $mini_skipped -ne 0 ]]; then
    VERDICTS="$VERDICTS 未执行"
else
    VERDICTS="$VERDICTS PASS"
fi
echo "  [G-2] backend=$backend_code firmware=$fw_code miniprogram=$([ $mini_skipped -eq 0 ] && echo $mini_code || echo SKIP) 日志=$G2_LOG"

# ---------------------------------------------------------------- G-3
run_and_record G-3 "gate_real_device_evidence.sh" \
    bash "$ROOT/infra/ci/gate_real_device_evidence.sh" "$ROOT"

# ---------------------------------------------------------------- G-4
run_and_record G-4 "gate_calibration.sh" \
    bash "$ROOT/infra/ci/gate_calibration.sh" "$ROOT"

# ---------------------------------------------------------------- G-5
(
    cd "$ROOT/backend" && node test/place-privacy-e2e.mjs &&
    bad=$(grep -rn "place_index_enabled" src | grep -v "src/privacy/" | grep -c . || true) &&
    test "$bad" -eq 0
) >"$TMPBASE/logs/G-5.log" 2>&1
g5_code=$?
if [[ $g5_code -eq 0 ]]; then VERDICTS="$VERDICTS PASS"; else VERDICTS="$VERDICTS FAIL"; fi
echo "  [G-5] place-privacy-e2e exit=$g5_code 日志=$TMPBASE/logs/G-5.log"

# ---------------------------------------------------------------- G-6
run_and_record G-6 "gate_metrics_snapshot.sh" \
    bash "$ROOT/infra/ci/gate_metrics_snapshot.sh" "$ROOT"

# ---------------------------------------------------------------- G-7
run_and_record G-7 "gate_copy_consistency.sh" \
    bash "$ROOT/infra/ci/gate_copy_consistency.sh" "$ROOT"

# ---------------------------------------------------------------- 汇总表
echo ""
echo "── 7 行判定表 ──────────────────────────────────────────────────────────────"
printf '  %-4s %-12s %-10s %s\n' "门禁" "名称" "判定" "证据路径"
i=1
for id in $IDS; do
    name=$(printf '%s\n' "$NAMES" | cut -d' ' -f$i)
    verdict=$(printf '%s\n' "$VERDICTS" | cut -d' ' -f$((i + 1)))
    evidence="${EVIDENCE[$((i - 1))]}"
    printf '  %-4s %-12s %-10s %s\n' "$id" "$name" "$verdict" "$evidence"
    i=$((i + 1))
done

echo ""
OVERALL=0
i=1
for id in $IDS; do
    verdict=$(printf '%s\n' "$VERDICTS" | cut -d' ' -f$((i + 1)))
    if [[ "$verdict" != "PASS" ]]; then OVERALL=1; fi
    i=$((i + 1))
done
if [[ $OVERALL -eq 0 ]]; then
    echo "  总判定: PASS（7/7）"
else
    echo "  总判定: FAIL（存在 FAIL / 未执行 / SKIP，SKIP 不计入全绿）"
    echo "  发版口径: 内部版需 G-2+G-3；对外版需 G-1~G-7 全绿。"
fi
echo "  完整日志: $TMPBASE/logs"

exit "$OVERALL"
