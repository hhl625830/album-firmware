#!/usr/bin/env bash
#
# gate_cross_household.sh — G-1 跨户隔离门禁（V1.7 Batch A / T27）
#
# 通过条件（全部满足才退出 0）：
#   1. 三个 e2e 脚本全部退出 0；
#   2. 失败断言总数 = 0；
#   3. 红队用例（越权/跨户尝试）**至少 20 条**，且每条都打出
#      「路径 + 响应码 + 判定」—— 门禁不允许只打印 PASS，
#      因为"只打印 PASS"的门禁看不出它到底测了哪条路径。
#
# 纪律（照抄 check_fw_layering.sh:11）：
#   - macOS 自带 bash 3.2 兼容：**不使用关联数组**；计数器一律用 grep -c 现算
#     （while read 在管道里跑在子 shell，累加会丢）。
#   - SKIP 不算 PASS：这里没有 SKIP 分支，任何一步不满足都是 FAIL。
#
# 用法：infra/ci/gate_cross_household.sh [仓库根目录]

set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
BACKEND="$ROOT/backend"

if [[ ! -d "$BACKEND" ]]; then
    echo "FAIL: 找不到 $BACKEND"
    exit 1
fi
if [[ ! -f "$BACKEND/dist/main.js" ]]; then
    echo "FAIL: 缺少 $BACKEND/dist/main.js —— 先跑 (cd backend && npm run build)"
    exit 1
fi

TMPBASE="$(mktemp -d "${TMPDIR:-/tmp}/gate-cross-household.XXXXXX")"
LOGS="$TMPBASE/logs"
mkdir -p "$LOGS"

# 脚本清单：名字:相对 backend 的路径
SCRIPTS="member-e2e:test/member-e2e.mjs
display-result-e2e:test/display-result-e2e.mjs
claim-cross-household:test/claim-cross-household.mjs"

TOTAL_ASSERT=0
TOTAL_FAIL=0
SCRIPT_FAIL=0

echo "G-1 跨户隔离门禁"
echo "  仓库: $ROOT"
echo ""

#--------------------------------------------------------------- 1. 跑三个脚本
# 用 here-string 而不是管道喂 while read：管道里的 read 循环在子 shell，
# 变量改动带不回来（bash 3.2 没有 lastpipe）。
while IFS= read -r pair; do
    [[ -z "$pair" ]] && continue
    name="${pair%%:*}"
    rel="${pair#*:}"
    log="$LOGS/$name.log"
    printf '▶ %s ... ' "$name"
    ( cd "$BACKEND" && node "$rel" ) >"$log" 2>&1
    code=$?
    if [[ $code -eq 0 ]]; then
        echo "OK"
    else
        echo "FAIL(exit=$code)"
        SCRIPT_FAIL=$((SCRIPT_FAIL + 1))
    fi
done <<EOF
$SCRIPTS
EOF

echo ""
echo "── 逐脚本判定（断言条数 / 失败条数 / 退出码）────────────────────────────────"
printf '  %-24s %10s %10s %8s  %s\n' "脚本" "断言" "失败" "退出码" "判定"
printf '  %-24s %10s %10s %8s  %s\n' "------------------------" "----------" "----------" "--------" "--------"

while IFS= read -r pair; do
    [[ -z "$pair" ]] && continue
    name="${pair%%:*}"
    log="$LOGS/$name.log"

    # 脚本自己打印的收尾行：`ALL PASS  pass=NN fail=NN` / `FAILED  pass=NN fail=NN`
    summary="$(grep -E 'pass=[0-9]+ fail=[0-9]+' "$log" | tail -1)"
    asserts=0
    fails=0
    if [[ -n "$summary" ]]; then
        asserts="${summary##*pass=}"
        asserts="${asserts%% *}"
        fails="${summary##*fail=}"
    fi
    if [[ ! "$asserts" =~ ^[0-9]+$ ]]; then asserts=0; fi
    if [[ ! "$fails" =~ ^[0-9]+$ ]]; then fails=0; fi

    TOTAL_ASSERT=$((TOTAL_ASSERT + asserts))
    TOTAL_FAIL=$((TOTAL_FAIL + fails))

    verdict="FAIL"
    if [[ "$fails" -eq 0 && "$asserts" -gt 0 ]]; then
        verdict="PASS"
    fi
    printf '  %-24s %10s %10s %8s  %s\n' "$name" "$asserts" "$fails" "-" "$verdict"
done <<EOF
$SCRIPTS
EOF

echo ""
echo "── 红队清单：每条越权尝试的路径 + 响应码 + 判定 ─────────────────────────────"
cat "$LOGS"/*.log >"$TMPBASE/all.log" 2>/dev/null || true
REDTEAM_COUNT="$(grep -c '^REDTEAM ' "$TMPBASE/all.log" || true)"
if [[ ! "$REDTEAM_COUNT" =~ ^[0-9]+$ ]]; then REDTEAM_COUNT=0; fi

grep '^REDTEAM ' "$TMPBASE/all.log" | while IFS=' ' read -r _tag method path status verdict; do
    printf '  %-6s %-52s %4s  %s\n' "$method" "$path" "$status" "$verdict"
done

echo ""
echo "── 判定 ────────────────────────────────────────────────────────────────────"
printf '  断言条数(合计)     : %s\n' "$TOTAL_ASSERT"
printf '  失败条数(合计)     : %s\n' "$TOTAL_FAIL"
printf '  红队用例条数       : %s（要求 ≥20）\n' "$REDTEAM_COUNT"
printf '  脚本失败数         : %s\n' "$SCRIPT_FAIL"
printf '  证据日志           : %s\n' "$LOGS"

EXIT_CODE=0
[[ "$TOTAL_FAIL" -ne 0 ]] && EXIT_CODE=1
[[ "$SCRIPT_FAIL" -ne 0 ]] && EXIT_CODE=1
[[ "$TOTAL_ASSERT" -lt 100 ]] && EXIT_CODE=1
[[ "$REDTEAM_COUNT" -lt 20 ]] && EXIT_CODE=1

if [[ "$EXIT_CODE" -eq 0 ]]; then
    echo "  G-1 判定            : PASS"
else
    echo "  G-1 判定            : FAIL"
    if [[ "$REDTEAM_COUNT" -lt 20 ]]; then
        echo "    原因：红队用例只有 $REDTEAM_COUNT 条，低于 20 条下限（门禁不许少于清单）"
    fi
    if [[ "$TOTAL_ASSERT" -lt 100 ]]; then
        echo "    原因：断言总数只有 $TOTAL_ASSERT 条，疑似脚本没跑完"
    fi
fi

rm -rf "$TMPBASE"
exit "$EXIT_CODE"
