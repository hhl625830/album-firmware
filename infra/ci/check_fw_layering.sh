#!/usr/bin/env bash
#
# check_fw_layering.sh — 固件分层门禁（开发文档 §1.2 / §8.1）
#
# 校验三件事，任一违反即退出码 1（阻断合并）：
#   1. app_display / app_ui_model 不得出现 app_net / app_mqtt（禁止渲染层直接联网）；
#   2. 每个组件的依赖必须落在 §1.2 的"允许依赖"表内；
#   3. 任何 app_* 组件不得依赖 main（禁止反向依赖装配层）。
#
# 兼容 bash 3.2（macOS 自带），不使用关联数组。
# 用法：infra/ci/check_fw_layering.sh [仓库根目录]
set -uo pipefail

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
COMP_DIR="$ROOT/firmware/components"

if [[ ! -d "$COMP_DIR" ]]; then
    echo "FAIL: 找不到 $COMP_DIR"
    exit 1
fi

# §1.2 允许依赖表：第一列组件名，其后为允许的 app_* 依赖
ALLOW_TABLE=$(cat <<'TABLE'
app_core
app_storage app_core
app_display app_core app_ui_model app_storage app_als
app_ui_model app_core
app_touch app_core
app_photo app_core app_storage app_net
app_audio app_core
app_voice app_core app_audio app_net
app_net app_core
app_wifisetup app_core app_net
app_ble app_core app_net
app_mqtt app_core app_net
app_ota app_core app_net
app_console app_core app_audio app_net app_touch app_voice app_ble
app_telemetry app_core app_audio
app_als app_core
TABLE
)

# 生成目录：由 idf.py gen-bmgr-config 产出，不属手写组件，不参与登记校验
GENERATED_DIRS="gen_bmgr_codes"

# 非 app_* 依赖白名单：ESP-IDF 基础组件、官方驱动、BSP 与第三方库统一前缀放行
PLATFORM_RE='^(esp_[a-z0-9_]+|freertos|log|heap|nvs_flash|soc|hal|driver|spi_flash|bootloader_support|app_update|fatfs|sdmmc|vfs|lwip|mbedtls|tcpip_adapter|newlib|pthread|picolibc|protobuf-c|json|cbor|mqtt|mdns|console|efuse|touch_element|bt|lvgl__[a-z0-9_]+|espressif__[a-z0-9_-]+|esp_common)$'

fail=0

# 打印某组件的允许依赖；未登记返回 UNKNOWN
allow_of() {
    local line
    line=$(printf '%s\n' "$ALLOW_TABLE" | awk -v c="$1" '$1 == c { print; exit }')
    if [[ -z "$line" ]]; then
        echo "UNKNOWN"
        return
    fi
    printf '%s\n' "${line#* }" | sed 's/^[[:space:]]*//'
}

# 取 CMakeLists.txt 中 REQUIRES / PRIV_REQUIRES 列表里的标识符
extract_reqs() {
    awk '
        /REQUIRES/ { inlist = 1 }
        inlist {
            line = $0
            sub(/#.*/, "", line)
            print line
            if (line ~ /\)/) { inlist = 0 }
        }
    ' "$1" | tr ' ()' '\n\n\n' | grep -E '^[A-Za-z0-9_]+$' \
        | grep -vE '^(idf_component_register|SRCS|INCLUDE_DIRS|PRIV_INCLUDE_DIRS|REQUIRES|PRIV_REQUIRES|PUBLIC_REQUIRES|EMBED_FILES|EMBED_TXTFILES|LDFRAGMENTS|KCONFIG|KCONFIG_PROJBUILD|WHOLE_ARCHIVE)$'
}

checked=0
for dir in "$COMP_DIR"/*/; do
    name="$(basename "$dir")"
    cmake="$dir/CMakeLists.txt"
    case " $GENERATED_DIRS " in *" $name "*) continue ;; esac
    [[ -f "$cmake" ]] || continue

    allowed=$(allow_of "$name")
    if [[ "$allowed" == "UNKNOWN" ]]; then
        echo "FAIL: 未登记组件 ${name}（§1.2 表里没有它；新增组件必须先进文档）"
        fail=1
        continue
    fi
    checked=$((checked + 1))

    while read -r dep; do
        [[ -z "$dep" ]] && continue

        if [[ "$dep" == "main" ]]; then
            echo "FAIL: ${name} 依赖 main（禁止反向依赖装配层）"
            fail=1
        elif [[ "$dep" == "app_update" || "$dep" == "app_trace" ]]; then
            : # ESP-IDF 自带组件，名字撞上 app_* 前缀，不属于本工程域命名空间
        elif [[ "$dep" == app_* ]]; then
            if [[ " $allowed " != *" $dep "* ]]; then
                echo "FAIL: ${name} 依赖 ${dep}，但 §1.2 只允许 [${allowed:-无}]"
                fail=1
            fi
            if [[ ("$name" == "app_display" || "$name" == "app_ui_model") && ("$dep" == "app_net" || "$dep" == "app_mqtt") ]]; then
                echo "FAIL: ${name} 依赖 ${dep}（渲染/模型层不得直接联网，必须走 app_core 事件）"
                fail=1
            fi
        elif ! [[ "$dep" =~ $PLATFORM_RE ]]; then
            echo "FAIL: ${name} 依赖未知组件 ${dep}（不在平台白名单内）"
            fail=1
        fi
    done < <(extract_reqs "$cmake")
done

# V1.9 §2.5：角标可见性唯一真源 app_scene_shows_wifi_badge()。
# app_touch 不得自己枚举 WIFI_* 场景，否则会出现「页面隐藏角标、点那个位置却进扫描」
# 的隐形入口。这里用 0 字面量做静态护栏（T34b 起生效，T35 加场景后仍必须为 0）。
wifi_hits=$(grep -R "SCENE_WIFI_" "$ROOT/firmware/components/app_touch" 2>/dev/null | wc -l | tr -d ' ')
if [[ "$wifi_hits" != "0" ]]; then
    echo "FAIL: app_touch 出现 ${wifi_hits} 处 SCENE_WIFI_ 字面量（可见性必须走 app_scene_shows_wifi_badge）"
    fail=1
fi

if [[ $fail -ne 0 ]]; then
    echo "分层门禁：FAILED"
    exit 1
fi

echo "分层门禁：PASS（$checked 个组件）"
