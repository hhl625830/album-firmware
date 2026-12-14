#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

# 三条判据收在一个函数里：生产传真实仓库根 --self-test 传临时副本根，
# 二者走完全相同的 rg 规则，自测才有意义。
# 注意用 -g 限定扫描域而不是把 `app_event*` 这类 glob 直接交给 rg：
# 未匹配的 glob 会作为字面量路径让 rg 返回 2，在 `if rg` 里被误判成「无违例」。
check_privacy() {
  local root="$1"
  local comps="$root/firmware/components"
  local fail=0

  # ① 事件/UI 不得命名或携带 BSSID。
  # 只匹配小写 bssid：C 标识符就是这个形态；app_event.h 里两处大写 "BSSID"
  # 是「结构里没有 BSSID 字段」「禁止塞 BSSID/MAC」的说明性注释，不是违例。
  if rg -n \
      -g '**/app_event*/**' \
      -g '**/app_core/include/app_event.h' \
      -g '**/app_wifisetup/**' \
      -g '**/app_ui_model/**' \
      -g '**/app_display/**' \
      'bssid' "$comps" >/dev/null 2>&1; then
    echo "FAIL: Wi-Fi 事件/UI 不得携带或命名 BSSID"
    fail=1
  fi

  # ② 日志不得直接打印口令/密码明文。
  if rg -n \
      -g '**/app_net/**' \
      -g '**/app_wifisetup/**' \
      'APP_LOG[A-Z]*\([^\n]*(s_psk|s_prov_creds\.psk|password=|psk=)' \
      "$comps" >/dev/null 2>&1; then
    echo "FAIL: 日志不得直接打印口令或密码明文"
    fail=1
  fi

  # ③ 上行载荷（MQTT / 遥测）不得出现扫描/凭据字段。
  # app_net.c 里的 wifi_ap_record_t 是扫描读取处（隐私边界内），不属于上行构造，
  # 故这里只扫两个专用上行组件；app_net 的凭据打印由 ② 覆盖。
  if rg -n \
      -g '**/app_mqtt/**' \
      -g '**/app_telemetry/**' \
      'wifi_ap|bssid|psk' "$comps" >/dev/null 2>&1; then
    echo "FAIL: 上行载荷不得出现 wifi_ap/bssid/psk"
    fail=1
  fi

  return "$fail"
}

# --self-test：在临时副本上各注错一次，证明三条判据都真的会 FAIL；
# 同时验证干净副本仍然 PASS。临时目录由 EXIT trap 清理，绝不落盘残留。
if [[ "${1:-}" == "--self-test" ]]; then
  SELFTEST_TMP="$(mktemp -d)"
  trap 'rm -rf "$SELFTEST_TMP"' EXIT

  clean="$SELFTEST_TMP/clean"
  for d in app_core/include app_wifisetup app_ui_model app_display app_net app_mqtt app_telemetry; do
    mkdir -p "$clean/firmware/components/$d"
    printf '/* clean placeholder */\nint gate_self_test_ok;\n' > "$clean/firmware/components/$d/placeholder.c"
  done
  # app_core/include 的那份按真实文件名放，确保 -g '**/app_core/include/app_event.h' 命中
  printf '/* clean placeholder */\n' > "$clean/firmware/components/app_core/include/app_event.h"
  rm -f "$clean/firmware/components/app_core/include/placeholder.c"

  st_fail=0

  echo "== 干净样本：期望 PASS"
  if check_privacy "$clean"; then
    echo "  ok: 干净代码 PASS"
  else
    echo "  FAIL: 干净代码被误判为违例"
    st_fail=1
  fi

  inject_case() {
    local name="$1" rel="$2" payload="$3" expect="$4"
    local dir="$SELFTEST_TMP/$name"
    cp -R "$clean" "$dir"
    printf '%s\n' "$payload" >> "$dir/firmware/components/$rel"
    local out rc
    if out="$(check_privacy "$dir" 2>&1)"; then rc=0; else rc=$?; fi
    echo "== 注错样本 ${name}：期望 FAIL"
    if [[ $rc -eq 0 ]]; then
      echo "  FAIL: 违例未被拦截（${name}）"
      st_fail=1
    elif [[ "$out" != *"$expect"* ]]; then
      echo "  FAIL: 命中的不是目标判据（${name}）→ $out"
      st_fail=1
    else
      echo "  ok: 违例被目标判据拦截（${name}）→ $out"
    fi
  }

  inject_case bssid_event app_core/include/app_event.h \
    'uint8_t bssid[6]; /* injected violation */' 'BSSID'
  inject_case psk_log app_wifisetup/placeholder.c \
    'APP_LOGW(TAG, "leak", "psk=%s", s_psk); /* injected violation */' '口令'
  inject_case wifi_ap_uplink app_mqtt/placeholder.c \
    'snprintf(body, sizeof(body), "wifi_ap=%s", ap); /* injected violation */' 'wifi_ap'

  if [[ $st_fail -ne 0 ]]; then
    echo "check_wifi_privacy self-test：FAILED"
    exit 1
  fi
  echo "check_wifi_privacy self-test：PASS（干净样本 1/1 + 注错样本 3/3）"
  exit 0
fi

cd "$ROOT"
if check_privacy "$ROOT"; then
  echo "Wi-Fi 隐私门禁：PASS"
else
  exit 1
fi
