#!/usr/bin/env bash
#
# 小程序页面逻辑断言（纯 Node，不需要微信开发者工具）
#
# 覆盖的是"不值得靠读代码确认"的部分：写操作的错误分支、连点守卫、跳转时机。
# 页面自身的函数由 harness 从源码抽取，测试里不手抄任何常量 —— 否则产品代码改了、测试还绿。
#
# 跑法：bash test/run.sh
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
fail=0
ran=0

for f in "$HERE"/test-*.js; do
    [ -e "$f" ] || continue   # bash 3.2 下 nullglob 不可靠，用存在性判断
    ran=$((ran + 1))
    echo "== $(basename "$f")"
    node "$f" || fail=1
done

if [ "$ran" -eq 0 ]; then
    echo "没有找到 test-*.js"
    exit 1
fi

[ "$fail" -eq 0 ] && echo "全部通过（$ran 个文件）" || echo "有失败用例"
exit "$fail"
