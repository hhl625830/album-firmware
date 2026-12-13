#!/usr/bin/env bash
#
# gate_cross_household.sh — G-1 跨户隔离门禁（V1.7 Batch A / T27 + 验收加固）
#
# 通过条件（全部满足才退出 0）：
#   1. 三个 e2e 脚本全部退出 0；
#   2. 失败断言总数 = 0；
#   3. 红队清单**逐条命中**：脚本内置一份精确清单（case_id + 方法 + 路径 + 响应码 + 判定），
#      少一条即 FAIL 并指出缺哪一条；
#   4. **不留未登记条目**：实际跑出来的红队条目若不在清单里，同样 FAIL（清单必须显式登记）。
#
# 为什么从"总数 ≥20"改成"逐条命中"：
# 数总数时，删掉任何一条用例仍然 PASS（27→26 也满足 ≥20），门禁就退化成"看起来有 20 条"。
# 现在漏一条就红，加一条也必须先登记 —— 清单本身就是这份门禁的规格说明。
#
# 纪律（照抄 check_fw_layering.sh:11）：
#   - macOS 自带 bash 3.2 兼容：**不使用关联数组**；计数器一律落文件后用 grep -c 现算
#     （while read 在管道/重定向里跑在子 shell，变量累加会丢）。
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

SCRIPTS="member-e2e:test/member-e2e.mjs
display-result-e2e:test/display-result-e2e.mjs
claim-cross-household:test/claim-cross-household.mjs"

#------------------------------------------------------------------------------ 红队清单
# 格式：case_id|方法|路径（uuid 归一为 :id）|响应码|判定
# 修改规则：**新增一条用例必须在这里加一行**，否则门禁按"未登记条目"报 FAIL。
CHECKLIST="$TMPBASE/checklist.txt"
cat >"$CHECKLIST" <<'CHECKLIST'
join_cross_household|POST|/v1/members/join|200|ALLOW(多身份)
join_code_not_found|POST|/v1/members/join|400|DENY(码不存在)
join_code_format|POST|/v1/members/join|400|DENY(格式)
join_code_reused|POST|/v1/members/join|400|DENY(码复用)
join_code_expired|POST|/v1/members/join|400|DENY(码过期)
join_over_limit|POST|/v1/members/join|400|DENY(超上限)
owner_leave|POST|/v1/members/leave|409|DENY(户主退出)
dissolve_after_dissolved|POST|/v1/members/dissolve|401|DENY(已解散)
dissolve_by_member|POST|/v1/members/dissolve|403|DENY(非户主)
dissolved_household_me|GET|/v1/households/me|401|DENY(已解散)
invite_by_member|POST|/v1/members/invites|403|DENY(非户主)
invite_over_limit|POST|/v1/members/invites|400|DENY(超上限)
transfer_by_member|POST|/v1/members/owner|403|DENY(非户主)
remove_by_member|DELETE|/v1/members/:id|403|DENY(非户主)
remove_by_demoted|DELETE|/v1/members/:id|403|DENY(非户主)
remove_self|DELETE|/v1/members/:id|400|DENY(移除自己)
removed_assets|GET|/v1/assets|401|DENY(已移除)
removed_household_me|GET|/v1/households/me|401|DENY(已移除)
removed_members|GET|/v1/members|401|DENY(已移除)
removed_albums|GET|/v1/albums/templates|401|DENY(已移除)
removed_upload|POST|/v1/uploads/tickets|401|DENY(已移除)
refresh_after_removal|POST|/v1/auth/refresh|401|DENY(已移除)
revive_after_relogin|GET|/v1/households/me|401|DENY(复活尝试)
display_foreign_device|POST|/v1/devices/:id/display|404|DENY(跨户下发)
display_foreign_asset|POST|/v1/devices/:id/display|404|DENY(跨户资产)
download_device_route_with_session|GET|/v1/assets/:id/download-url|401|DENY(令牌类型)
claim_other_household|POST|/v1/devices/claim|409|DENY(跨户夺机)
CHECKLIST

# 注释行不算清单条目（便于临时禁用某条做反例验证，不会被当成一条"缺的用例"打印）
CHECKLIST_N="$(grep -c '^[^#]' "$CHECKLIST" || true)"
if [[ ! "$CHECKLIST_N" =~ ^[0-9]+$ ]]; then CHECKLIST_N=0; fi
sed '/^[[:space:]]*#/d' "$CHECKLIST" >"$TMPBASE/checklist.active"
CHECKLIST="$TMPBASE/checklist.active"

echo "G-1 跨户隔离门禁"
echo "  仓库    : $ROOT"
echo "  红队清单: $CHECKLIST_N 条（逐条命中，不是数总数）"
echo ""

#------------------------------------------------------------------ 1. 跑三个 e2e 脚本
SCRIPT_FAIL=0
while IFS= read -r pair; do
    [[ -z "$pair" ]] && continue
    name="${pair%%:*}"
    rel="${pair#*:}"
    printf '▶ %s ... ' "$name"
    if ( cd "$BACKEND" && node "$rel" ) >"$LOGS/$name.log" 2>&1; then
        echo "OK"
    else
        echo "FAIL(exit=$?)"
        SCRIPT_FAIL=$((SCRIPT_FAIL + 1))
    fi
done <<EOF
$SCRIPTS
EOF

TOTAL_ASSERT=0
TOTAL_FAIL=0

echo ""
echo "── 逐脚本判定（断言条数 / 失败条数）────────────────────────────────────────"
printf '  %-24s %10s %10s  %s\n' "脚本" "断言" "失败" "判定"

while IFS= read -r pair; do
    [[ -z "$pair" ]] && continue
    name="${pair%%:*}"
    log="$LOGS/$name.log"

    # 脚本收尾行：`ALL PASS  pass=NN fail=NN` / `FAILED  pass=NN fail=NN`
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
    if [[ "$fails" -eq 0 && "$asserts" -gt 0 ]]; then verdict="PASS"; fi
    printf '  %-24s %10s %10s  %s\n' "$name" "$asserts" "$fails" "$verdict"
done <<EOF
$SCRIPTS
EOF

#------------------------------------------------ 2. 归一化红队输出（uuid → :id）
cat "$LOGS"/*.log >"$TMPBASE/all.log" 2>/dev/null || true
RT="$TMPBASE/redteam.txt"
: >"$RT"
grep '^REDTEAM ' "$TMPBASE/all.log" 2>/dev/null | while IFS=' ' read -r _tag cid method path status verdict; do
    [[ -z "$verdict" ]] && continue
    norm="$(printf '%s' "$path" | sed -E 's/[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}/:id/g')"
    printf '%s %s %s %s %s\n' "$cid" "$method" "$norm" "$status" "$verdict"
done >"$RT"
sort -u "$RT" -o "$RT"
RT_N="$(grep -c . "$RT" || true)"
if [[ ! "$RT_N" =~ ^[0-9]+$ ]]; then RT_N=0; fi

echo ""
echo "── 红队清单逐条核对（case_id / 方法 / 路径 / 响应码 / 判定）──────────────────"
printf '  %-38s %-6s %-32s %5s  %s\n' "case_id" "方法" "路径" "码" "判定"
while IFS=' ' read -r cid method path status verdict; do
    [[ -z "$cid" ]] && continue
    printf '  %-38s %-6s %-32s %5s  %s\n' "$cid" "$method" "$path" "$status" "$verdict"
done <"$RT"

# 清单 → 空格分隔，便于整行精确匹配
sed 's/|/ /g' "$TMPBASE/checklist.active" >"$TMPBASE/checklist.spaced"

MISSING="$TMPBASE/missing.txt"
: >"$MISSING"
while IFS='|' read -r cid method path status verdict; do
    [[ -z "$cid" ]] && continue
    key="$cid $method $path $status $verdict"
    hits="$(grep -cFx "$key" "$RT" || true)"
    if [[ ! "$hits" =~ ^[0-9]+$ ]]; then hits=0; fi
    if [[ "$hits" -lt 1 ]]; then printf '%s\n' "$key" >>"$MISSING"; fi
done <"$CHECKLIST"

EXTRA="$TMPBASE/extra.txt"
: >"$EXTRA"
while IFS= read -r line; do
    [[ -z "$line" ]] && continue
    if ! grep -Fxq "$line" "$TMPBASE/checklist.spaced"; then printf '%s\n' "$line" >>"$EXTRA"; fi
done <"$RT"

MISSING_N="$(grep -c . "$MISSING" || true)"
EXTRA_N="$(grep -c . "$EXTRA" || true)"
if [[ ! "$MISSING_N" =~ ^[0-9]+$ ]]; then MISSING_N=0; fi
if [[ ! "$EXTRA_N" =~ ^[0-9]+$ ]]; then EXTRA_N=0; fi

if [[ "$MISSING_N" -gt 0 ]]; then
    echo ""
    echo "  ✗ 清单里有 $MISSING_N 条**没有出现**（用例被删 / 改路径 / 判定变了）："
    while IFS= read -r line; do
        echo "      缺: $line"
    done <"$MISSING"
fi
if [[ "$EXTRA_N" -gt 0 ]]; then
    echo ""
    echo "  ✗ 实际跑出 $EXTRA_N 条**未登记**的红队用例（请在上面的 CHECKLIST 里补行）："
    while IFS= read -r line; do
        echo "      未登记: $line"
    done <"$EXTRA"
fi

echo ""
echo "── 判定 ────────────────────────────────────────────────────────────────────"
printf '  断言条数(合计)     : %s\n' "$TOTAL_ASSERT"
printf '  失败条数(合计)     : %s\n' "$TOTAL_FAIL"
printf '  红队清单           : %s 条，实测 %s 条\n' "$CHECKLIST_N" "$RT_N"
printf '  清单缺失 / 未登记  : %s / %s\n' "$MISSING_N" "$EXTRA_N"
printf '  脚本失败数         : %s\n' "$SCRIPT_FAIL"
printf '  证据日志           : %s\n' "$LOGS"

EXIT_CODE=0
[[ "$TOTAL_FAIL" -ne 0 ]] && EXIT_CODE=1
[[ "$SCRIPT_FAIL" -ne 0 ]] && EXIT_CODE=1
[[ "$TOTAL_ASSERT" -lt 100 ]] && EXIT_CODE=1
[[ "$MISSING_N" -ne 0 ]] && EXIT_CODE=1
[[ "$EXTRA_N" -ne 0 ]] && EXIT_CODE=1
[[ "$RT_N" -ne "$CHECKLIST_N" ]] && EXIT_CODE=1

if [[ "$EXIT_CODE" -eq 0 ]]; then
    echo "  G-1 判定            : PASS（清单 $CHECKLIST_N 条逐条命中）"
else
    echo "  G-1 判定            : FAIL"
fi

rm -rf "$TMPBASE"
exit "$EXIT_CODE"
