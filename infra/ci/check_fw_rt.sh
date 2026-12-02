#!/usr/bin/env bash
#
# check_fw_rt.sh — 固件实时性门禁（技术方案 §4.2 / 开发文档 §8.1）
#
# 校验五件事，任一违反即退出码 1（阻断合并）：
#   1. 任务只能经 app_task_create() 创建：除 app_core/app_task.c 外不得出现 xTaskCreate*；
#   2. 实时域（app_audio / app_voice / app_display）不得做堆分配（缓冲必须预分配）；
#   3. 实时域不得出现 portMAX_DELAY（意味着无限期阻塞，等于放弃期限）；
#   4. esp_task_wdt_add() 只允许出现在 app_task.c（否则绕过任务表订阅看门狗）；
#   5. 任务表自洽：实时域=核1+订阅看门狗、优先级严格递减、栈 ≥2048。
#
# 兼容 bash 3.2（macOS 自带），不使用关联数组。
# 用法：infra/ci/check_fw_rt.sh [仓库根目录]
set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
FW="$ROOT/firmware"
CORE="$FW/components/app_core"
TABLE="$CORE/app_task.c"

fail=0
note() { printf '  %s\n' "$*"; }
die()  { printf 'FAIL: %s\n' "$*"; fail=1; }

# 过滤掉注释行（文档里会引用 xTaskCreate() 这类符号名，不该算违规）
drop_comments() {
    awk '{
        i = index($0, ":"); rest = substr($0, i + 1);
        j = index(rest, ":"); code = substr(rest, j + 1);
        sub(/^[[:space:]]+/, "", code);
        if (code ~ /^[*]/ || code ~ /^\/\// || code ~ /^\/\*/) next;
        print;
    }'
}

GREP_OPTS=(--include='*.c' --include='*.h' --exclude-dir=build --exclude-dir=managed_components)

if [[ ! -d "$FW/components" ]]; then
    echo "FAIL: 找不到 $FW/components"
    exit 1
fi

# 实时域目录：错过期限会被用户看见的三个域
RT_DIRS="app_audio app_voice app_display"

# ---------- 1. 任务创建必须走任务表 ----------
offenders=$(grep -rn "${GREP_OPTS[@]}" -E '\bxTaskCreate(PinnedToCore|Static|Restricted)?[[:space:]]*\(' \
            "$FW" 2>/dev/null | grep -v "$CORE/app_task.c" | drop_comments || true)
if [[ -n "$offenders" ]]; then
    die "发现绕过任务表直接创建任务（应调用 app_task_create()）："
    echo "$offenders" | while IFS= read -r l; do note "$l"; done
fi

# ---------- 2. 实时域禁止堆分配 ----------
for d in $RT_DIRS; do
    [[ -d "$FW/components/$d" ]] || continue
    offenders=$(grep -rn --include='*.c' --exclude-dir=build -E '\b(malloc|calloc|realloc|free)[[:space:]]*\(' \
                "$FW/components/$d" 2>/dev/null | drop_comments || true)
    if [[ -n "$offenders" ]]; then
        die "$d 属实时域，禁止运行期堆分配（改用静态/预分配缓冲）："
        echo "$offenders" | while IFS= read -r l; do note "$l"; done
    fi
done

# ---------- 3. 实时域禁止无限期阻塞 ----------
for d in $RT_DIRS; do
    [[ -d "$FW/components/$d" ]] || continue
    offenders=$(grep -rn --include='*.c' --include='*.h' --exclude-dir=build 'portMAX_DELAY' \
                "$FW/components/$d" 2>/dev/null | drop_comments || true)
    if [[ -n "$offenders" ]]; then
        die "$d 属实时域，禁止 portMAX_DELAY（必须用有界超时）："
        echo "$offenders" | while IFS= read -r l; do note "$l"; done
    fi
done

# ---------- 4. 看门狗订阅只能由任务表发起 ----------
offenders=$(grep -rn "${GREP_OPTS[@]}" -E '\besp_task_wdt_add(_user)?[[:space:]]*\(' \
            "$FW" 2>/dev/null | grep -v "$CORE/app_task.c" | drop_comments || true)
if [[ -n "$offenders" ]]; then
    die "看门狗订阅只能在 app_task.c 统一发起："
    echo "$offenders" | while IFS= read -r l; do note "$l"; done
fi

# ---------- 5. 任务表自洽 ----------
if [[ ! -f "$TABLE" ]]; then
    die "找不到任务表 $TABLE"
else
    rows=$(grep -c '^[[:space:]]*{[[:space:]]*APP_TASK_' "$TABLE" || true)
    if [[ "${rows:-0}" -lt 2 ]]; then
        die "任务表解析失败（匹配到 ${rows:-0} 行）"
    fi

    # 列序：{ id, "name", core, prio, stack, wdt, realtime, "deadline" }
    problems=$(grep -E '^[[:space:]]*\{[[:space:]]*APP_TASK_' "$TABLE" | awk -F',' '
        {
            id=$1; name=$2; core=$3; prio=$4; stack=$5; wdt=$6; rt=$7;
            gsub(/[^A-Z_0-9]/, "", id);
            gsub(/[^a-z_0-9]/, "", name);
            gsub(/[^0-9]/, "", core);
            gsub(/[^0-9]/, "", prio);
            gsub(/[^0-9]/, "", stack);
            gsub(/[^a-z]/, "", wdt);
            gsub(/[^a-z]/, "", rt);

            if (rt == "true" && core != 1)
                printf "%s: 实时域必须在核 1（当前 %s）\n", id, core;
            if (rt == "true" && wdt != "true")
                printf "%s: 实时域必须订阅看门狗\n", id;
            if (rt == "false" && wdt == "true")
                printf "%s: 非实时域不得订阅看门狗（会在 socket 上合法长阻塞）\n", id;
            if (stack + 0 < 2048)
                printf "%s: 栈 %s 小于 2048 字节下限\n", id, stack;
            if (prio + 0 >= 23)
                printf "%s: 优先级 %s 与 esp_wifi(23)/esp_timer(22) 冲突\n", id, prio;

            if (rt == "true") {
                if (rt_prev != "" && prio + 0 >= rt_prev + 0)
                    printf "%s: 实时域优先级必须严格递减（%s 在 %s 之后）\n", id, prio, rt_prev;
                rt_prev = prio;
            } else {
                if (bg_prev != "" && prio + 0 >= bg_prev + 0)
                    printf "%s: 非实时域优先级必须严格递减（%s 在 %s 之后）\n", id, prio, bg_prev;
                bg_prev = prio;
            }
        }' || true)

    if [[ -n "$problems" ]]; then
        die "任务表违反实时约束："
        echo "$problems" | while IFS= read -r l; do note "$l"; done
    fi
fi

# ---------- 6. 实时域禁止互斥锁 ----------
# 实时任务等一把 mutex = 主动放弃期限（优先级反转 / 阻塞）。实时域只许用队列、
# 计数信号量、临界区（portMUX）。BinaryMutex 虽无持有者，但命名仍属 mutex，一并禁。
for d in $RT_DIRS; do
    [[ -d "$FW/components/$d" ]] || continue
    offenders=$(grep -rn --include='*.c' --include='*.h' --exclude-dir=build \
                -E '\bxSemaphoreCreate(Mutex|RecursiveMutex|BinaryMutex)[[:space:]]*\(' \
                "$FW/components/$d" 2>/dev/null | drop_comments || true)
    if [[ -n "$offenders" ]]; then
        die "$d 属实时域，禁止互斥锁（优先级反转风险，改用队列/计数信号量/临界区）："
        echo "$offenders" | while IFS= read -r l; do note "$l"; done
    fi
done

# ---------- 7. esp_timer 必须钉在 CPU0 ----------
# audio_in 是 prio 22，与 esp_timer 同优先级；LVGL tick、语音链路计时都挂在 esp_timer
# 上。esp_timer 若落到 CPU1，会与 audio_in 同优先级轮转、互相推后 20ms 帧节拍。所以
# 必须显式钉 CPU0（CONFIG_ESP_TIMER_TASK_AFFINITY_CPU0=y），这条门禁防回退。
SDKCONFIG="$FW/sdkconfig"
DEFAULTS="$FW/sdkconfig.defaults"
# 优先校验构建实际使用的 sdkconfig；干净克隆里它被 gitignore，回退到入库的
# sdkconfig.defaults —— 否则门禁在本地和 CI 上必然红，逼人手动生成配置文件。
if [[ -f "$SDKCONFIG" ]]; then
    CFG="$SDKCONFIG"
elif [[ -f "$DEFAULTS" ]]; then
    CFG="$DEFAULTS"
    note "未生成 sdkconfig，回退校验 $(basename "$DEFAULTS")"
else
    die "找不到 sdkconfig 与 sdkconfig.defaults，无法校验 esp_timer 亲和性"
fi
if ! grep -q '^CONFIG_ESP_TIMER_TASK_AFFINITY_CPU0=y' "$CFG"; then
    die "esp_timer 必须钉在 CPU0（$(basename "$CFG") 需 CONFIG_ESP_TIMER_TASK_AFFINITY_CPU0=y，避免与 audio_in p22 同优先级竞争）"
fi

if [[ "$fail" -ne 0 ]]; then
    echo "fw_rt_gate=FAIL"
    exit 1
fi

echo "fw_rt_gate=PASS rows=${rows:-0} rt_dirs='$RT_DIRS'"
exit 0
