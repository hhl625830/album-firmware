#!/usr/bin/env bash
#
# check_fw_host.sh — 固件纯逻辑门禁（开发文档 §8.1）
#
# 为什么固件要有 host 单测：JSON 解析、命令去重、退避曲线、缓存淘汰这四类逻辑
# 与硬件无关，却决定"相框会不会执行错命令、会不会把屏幕上的照片删掉"。
# 把它们放进 host 单测，等于把必须在真机上碰运气才能发现的错误，改成每次提交必现。
#
# 校验两件事：
#   1. firmware/test/host 下全部用例通过（ASan/UBSan 开启）；
#   2. fixtures 不比后端源码旧（旧样本会静默放过后端字段改名）。
#
# 用法：infra/ci/check_fw_host.sh
set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
HOST="$ROOT/firmware/test/host"

if [[ ! -x "$HOST/run.sh" ]]; then
    echo "FAIL: 找不到可执行的 $HOST/run.sh"
    exit 1
fi

"$HOST/run.sh"
rc=$?

# 样本新鲜度：只警告不阻断（CI 环境未必装了后端依赖，不能因此卡住固件提交）
fixture="$HOST/fixtures/pending.json"
if [[ -f "$fixture" ]]; then
    newer=$(find "$ROOT/backend/src" -name '*.ts' -newer "$fixture" 2>/dev/null | head -1)
    if [[ -n "$newer" ]]; then
        echo "WARN: 后端源码比 fixtures 新（${newer}）"
        echo "      run: node firmware/test/host/fetch_fixtures.mjs"
    fi
else
    echo "WARN: 未生成 fixtures，契约测试被跳过"
    echo "      run: cd backend && npm run build && node firmware/test/host/fetch_fixtures.mjs"
fi

exit $rc
