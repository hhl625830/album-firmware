#!/usr/bin/env bash
#
# run.sh — 固件纯逻辑模块的 host 单测（无需硬件、无需 ESP-IDF）
#
# 为什么要有它：这些模块只依赖 libc，完全可以在 Mac / Linux 上用系统编译器跑。
# 把「只能上板才敢改」的部分压缩到最小，是这个 harness 存在的唯一目的。
#
# sanitizer 是默认开的：JSON 解析器吃的是不可信网络数据，越界读必须当场崩，
# 而不是等到现场变成"偶发死机"。
#
# 用法：firmware/test/host/run.sh [-v]     -v 显示每个用例的完整输出
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
CC="${CC:-cc}"
VERBOSE=0
[[ "${1:-}" == "-v" ]] && VERBOSE=1

CFLAGS=(-std=c11 -Wall -Wextra -Werror -O1 -g -fno-omit-frame-pointer)
# UBSan 在 Apple clang 上不打地址，用 undefined 即可；ASan 抓越界与 UAF
CFLAGS+=(-fsanitize=address,undefined)

INC=(
    -I"$HERE"
    # stubs/：产品源码（app_wifisetup.c 等）在 host 上编译所需的最小 ESP-IDF 头替身
    # （esp_timer / esp_heap_caps / esp_log / esp_err）。只有声明，实现由测试文件给。
    -I"$HERE/stubs"
    -I"$ROOT/firmware/components/app_core/include"
    -I"$ROOT/firmware/components/app_display/include"
    -I"$ROOT/firmware/components/app_net/include"
    -I"$ROOT/firmware/components/app_mqtt/include"
    -I"$ROOT/firmware/components/app_photo/include"
    -I"$ROOT/firmware/components/app_storage/include"
    -I"$ROOT/firmware/components/app_ui_model/include"
    -I"$ROOT/firmware/components/app_touch/include"
    -I"$ROOT/firmware/components/app_ota/include"
    -I"$ROOT/firmware/components/app_voice/include"
    -I"$ROOT/firmware/components/app_audio/include"
    -I"$ROOT/firmware/components/app_als/include"
    -I"$ROOT/firmware/components/app_ble/include"
    -I"$ROOT/firmware/components/app_wifisetup/include"
)

CORE="$ROOT/firmware/components/app_core"
NET="$ROOT/firmware/components/app_net"
MQTT="$ROOT/firmware/components/app_mqtt"
PHOTO="$ROOT/firmware/components/app_photo"
STORAGE="$ROOT/firmware/components/app_storage"
DISPLAY="$ROOT/firmware/components/app_display"
TOUCH="$ROOT/firmware/components/app_touch"
OTA="$ROOT/firmware/components/app_ota"
VOICE="$ROOT/firmware/components/app_voice"
AUDIO="$ROOT/firmware/components/app_audio"
ALS="$ROOT/firmware/components/app_als"
BLE="$ROOT/firmware/components/app_ble"
WIFISETUP="$ROOT/firmware/components/app_wifisetup"

OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

fail=0
total_pass=0
total_fail=0
RUN_ARGS=()   # 运行期参数（与编译输入分开，否则目录会被当成源文件）

run() {
    local name="$1"
    shift
    printf '  %-14s' "$name"

    if ! "$CC" "${CFLAGS[@]}" "${INC[@]}" "$@" -o "$OUT/$name" 2>"$OUT/$name.cc.log"; then
        echo "COMPILE FAIL"
        sed -n '1,25p' "$OUT/$name.cc.log"
        fail=1
        return
    fi

    # bash 3.2（macOS 自带）在 set -u 下展开空数组会报错，用 ${arr[@]+...} 兜住
    if ! "$OUT/$name" ${RUN_ARGS[@]+"${RUN_ARGS[@]}"} >"$OUT/$name.out" 2>&1; then
        fail=1
        echo "FAIL"
        if [[ $VERBOSE -eq 1 ]]; then
            cat "$OUT/$name.out"
        else
            grep -E 'FAIL|ERROR|runtime error' "$OUT/$name.out" | head -12
            tail -1 "$OUT/$name.out"
        fi
        return
    fi

    local line
    line="$(tail -1 "$OUT/$name.out")"
    local ok n
    ok="$(printf '%s' "$line" | sed -n 's/.*pass=\([0-9]*\).*/\1/p')"
    n="$(printf '%s' "$line" | sed -n 's/.*fail=\([0-9]*\).*/\1/p')"
    total_pass=$((total_pass + ${ok:-0}))
    total_fail=$((total_fail + ${n:-0}))
    echo "$line"
    [[ $VERBOSE -eq 1 ]] && cat "$OUT/$name.out"
}

echo "== host 单测（$($CC --version | head -1)）"

run t_json      "$HERE/t_json.c"     "$CORE/app_json.c"
run t_cmd_gate  "$HERE/t_cmd_gate.c" "$CORE/cmd_gate.c"
run t_net_retry "$HERE/t_net_retry.c" "$NET/net_retry.c"
# HTTP 槽位判据：任务串线 / 代际失效 / Range 残留，现场极难复现，纯逻辑穷举
run t_http_slot "$HERE/t_http_slot.c" "$NET/http_slot.c"
# MQTT broker 地址派生：从 base_url 取 host + 固定 1883，错了加速器名存实亡。
# -DAPP_MQTT_HOST_ONLY 让 app_mqtt.c 只编纯函数半部，不拉进 esp-mqtt / FreeRTOS。
run t_mqtt_url "$HERE/t_mqtt_url.c" "$MQTT/app_mqtt.c" -DAPP_MQTT_HOST_ONLY
# Wi-Fi PS 判据：配网 APSTA 误开 modem sleep 会让手机连不上热点，纯逻辑穷举
run t_wifi_ps "$HERE/t_wifi_ps_policy.c" "$NET/wifi_ps_policy.c"
run t_pair_flow "$HERE/t_pair_flow.c" "$NET/pair_flow.c" "$CORE/app_json.c" "$CORE/app_pair_text.c"
run t_cache_index "$HERE/t_cache_index.c" "$STORAGE/cache_index.c"
# cache_fs 用真实临时目录跑真文件操作：掉电残留、半张图、陌生文件这些只能靠真 FS 复现
run t_cache_fs  "$HERE/t_cache_fs.c" "$STORAGE/cache_fs.c" "$STORAGE/cache_index.c"
run t_cmd_exec  "$HERE/t_cmd_exec.c" "$PHOTO/cmd_exec.c" "$CORE/cmd_gate.c"
# 显示策略：没有屏幕也要能预演「这一刻该画什么」，否则黑屏/旧图冒充新图只能上板才发现
run t_disp_policy "$HERE/t_disp_policy.c" "$DISPLAY/disp_policy.c"
# 候选列表契约 + 候选条几何：解析器吃云端字节，几何由 display 画、touch 命中，算两遍必错位
run t_search_cand "$HERE/t_search_cand.c" "$CORE/app_search.c" "$CORE/cand_layout.c"
# 候选表与页码：翻页翻不动 / 点第 3 张出来第 4 张，都是这里的算术错了
run t_cand_table "$HERE/t_cand_table.c" "$CORE/cand_table.c"
# 触摸判据：点第几张、往哪翻 —— 体感问题，只能靠坐标穷举
run t_touch_policy "$HERE/t_touch_policy.c" "$TOUCH/touch_policy.c" "$CORE/cand_layout.c" "$CORE/ui_geom.c"
# 浏览缓存照片的下标推进：首尾环绕、当前不在索引、0/1 张 —— 错法都很安静
# （环绕错 → 第一张再往右滑就没反应；count==1 也前进 → 原地打转还报「换了一张」）
run t_browse     "$HERE/t_browse.c"
# 角标/横条几何：与 touch 命中同源。交集错了的表现是「点第 5 张照片，麦克风被静音了」
run t_ui_geom  "$HERE/t_ui_geom.c"  "$CORE/ui_geom.c" "$CORE/cand_layout.c"
run t_wifi_kbd "$HERE/t_wifi_kbd.c" "$CORE/wifi_kbd.c"
run t_wifi_flow "$HERE/t_wifi_flow.c" "$CORE/wifi_kbd.c"
# V1.9 Wi-Fi 覆盖页状态机（V1.9 验收记录 §七 已知边界 1 关闭）：
# 扫描收敛 / 选网 / 键盘 / 20s 超时 / 认证失败 / apply 失败 / EV_NET_UP 收敛 / cancel。
# 曾经因为「依赖 esp_timer，host 编不了」整块没测，藏了两个真机主路径死锁：
# publish 后清 AP 计数导致 select 必败；超时/认证失败后状态卡死导致重试必被拒。
run t_wifisetup "$HERE/t_wifisetup.c" "$WIFISETUP/app_wifisetup.c" "$CORE/wifi_kbd.c"
# 配对键盘：少一个数字键 = 含它的码永远输不进去，而这件事发生在拆箱第一天
run t_keypad "$HERE/t_keypad.c" "$CORE/keypad.c"
# SoftAP 配网表单：不可信 POST 字节的 URL 解码/长度校验，错了只能等真机配网失败才发现
run t_provision "$HERE/t_provision.c" "$CORE/provision.c"
# Captive portal DNS：把探测域名答成网关地址；压缩指针/截断/超长 QNAME 只能靠畸形输入穷举
run t_prov_dns  "$HERE/t_prov_dns.c"  "$NET/prov_dns.c"
# 升级：清单是不可信输入里权限最大的一种；Range 被忽略、摘要晚校验、确认时机，
# 这三样错了的后果都是"变砖"或"永远升不上去"，只能在 host 上穷举
run t_ota "$HERE/t_ota.c" "$OTA/ota_manifest.c" "$OTA/ota_sm.c" "$CORE/app_json.c"
# SCENE_FAULT 永久卡死回归：OTA 真失败进故障页后必须能自动/被事件拉回照片页
UI_MODEL="$ROOT/firmware/components/app_ui_model"
run t_fault_recovery "$HERE/t_fault_recovery.c" "$UI_MODEL/fault_recovery.c"
# 语音状态机：PRD 的四条时间线（5s 起音 / 1.2s 判停 / 10s 上限 / 400ms 下限）。
# 埋在任务体里就只能上板拿秒表测，而且「改阈值忘了改判断」这类错永远测不出来。
run t_voice_sm  "$HERE/t_voice_sm.c"  "$VOICE/voice_sm.c"
# 降混（采集层）+ carry（语音层）：两者在流水线上相邻，一起测才不会漏掉接缝。
# 320→512 的重排错一个样本就是"词尾被吃掉一个字"，只能靠逐样本对账
run t_voice_pcm "$HERE/t_voice_pcm.c" "$VOICE/voice_pcm.c" "$AUDIO/audio_pcm.c"
# 帧节拍期限看门狗：TWDT 只抓「卡死」抓不到「迟到」，±2ms 抖动只能靠假时间戳逐帧穷举
run t_audio_deadline "$HERE/t_audio_deadline.c" "$AUDIO/audio_deadline.c"
# 播放侧纯逻辑：单声道→双声道交织、尾帧补零、64 点正弦表（跨帧相位连续）。
# 错了的表现是「只有一侧响 / 尾帧杂音 / 帧间咔哒」，只能靠 host 逐样本对账
run t_audio_tone "$HERE/t_audio_tone.c" "$AUDIO/audio_tone.c" "$AUDIO/audio_pcm.c"
# 光照换算：增益/积分时间换算错了只会表现为「灯一暗就熄屏」，没有崩溃也没有日志
run t_als_policy "$HERE/t_als_policy.c" "$ALS/als_policy.c"
# 夜间策略：时钟基线 + 光感迟滞 + 唤醒锁，只靠上板观察无法穷举 30s/5s 门限
run t_night_policy "$HERE/t_night_policy.c" "$CORE/night_policy.c"
# V1.3 T04（A04/A05/A08/A09）：展示配置整份作废、低频/手动抢占/免打扰三分支、
# 提示不切场景、4 键手势与长按取消不清数据 —— 全部纯逻辑，接在既有 27 用例之后
run t_display_config "$HERE/t_display_config.c" "$CORE/display_config.c" "$CORE/app_json.c"
run t_slideshow "$HERE/t_slideshow.c" "$PHOTO/slideshow.c"
run t_disp_hint "$HERE/t_disp_hint.c" "$DISPLAY/disp_policy.c"
run t_app_key "$HERE/t_app_key.c" "$CORE/app_key.c"
# BLE 分片：丢片重传 / ACK 丢了重片 / 跳片 / v1 数据含 0xA5 误判 —— 真机都表现为「密码半截」
run t_ble_frag "$HERE/t_ble_frag.c" "$BLE/ble_frag.c"
# 凭据体：SSID\0PSK[\0BASE_URL] 三段切分。第三段是 base_url（IP 漂移自愈），
# 老格式两段体必须读成「没有 base_url」，尾随空段不能被当成空地址传下去。
run t_cred_body "$HERE/t_cred_body.c" "$BLE/cred_body.c"
# 首屏三态：未绑定直接出码 / 已绑定绝不显示码。纯内联判据，不链接任何 .c。
run t_home_scene "$HERE/t_home_scene.c"
# 主图加载失败的有界重试（2026-12-17 真机 SD DMA OOM →「照片无法显示」）：
# 纯头文件决策器，host 逐拍推进验「延时到点、可重试/不可重试、次数上限、回绕」。
run t_photo_retry "$HERE/t_photo_retry.c"
# feed 失败决策器：真机 FEED 环死锁的回归测试。数学（t_voice_pcm）全绿也漏掉的控制流 bug，
# 靠注入 [-302,-302,OK] 验证「失败不 consume carry + 连续失败 reset + 成功清零」。
run t_voice_feed "$HERE/t_voice_feed.c" "$VOICE/voice_feed.c"
# AEC 档位表：真机调参靠串口切档，这张表错了会表现为「切档没生效」且无法和算法效果区分
run t_aec_tuning "$HERE/t_aec_tuning.c" "$VOICE/aec_tuning.c"
# WAV 头 44 字节逐字节：后端 parseWav() 严格校验，头里错一个字节就是 400，设备侧只看到"没听清"
run t_voice_rec "$HERE/t_voice_rec.c" "$VOICE/voice_rec.c"
# 上行响应分类：设计 §2.10b 的 12 行映射表决定"用户看到哪句话"。
# 把 asr_empty 当成 not_found、把 400 当成"网络不好"，都不会在真机上抛异常，
# 只会让对客指标悄悄变差 —— 所以这 60 多条断言全部在 host 上穷举。
# 若已生成 fixtures，额外再吃 4 个真实后端样本（唯一能抓到"后端改字段名"的机制）。
if [[ -f "$HERE/fixtures/pending.json" ]]; then
    RUN_ARGS=("$HERE/fixtures")
fi
run t_voice_query "$HERE/t_voice_query.c" "$VOICE/voice_query.c" "$CORE/app_json.c" "$CORE/app_search.c"
RUN_ARGS=()

if [[ -f "$HERE/fixtures/pending.json" ]]; then
    RUN_ARGS=("$HERE/fixtures")
    run t_fixture "$HERE/t_fixture.c" "$CORE/app_json.c" "$CORE/cmd_gate.c" "$OTA/ota_manifest.c"
    run t_pair_claim "$HERE/t_pair_claim.c" "$CORE/app_json.c" "$NET/pair_flow.c" "$CORE/app_pair_text.c"
    RUN_ARGS=()
else
    echo "  t_fixture      跳过（未生成 fixtures，运行 $HERE/fetch_fixtures.mjs 生成）"
fi

echo
if [[ $fail -ne 0 ]]; then
    echo "host 单测：FAILED  pass=$total_pass fail=$total_fail"
    exit 1
fi
echo "host 单测：PASS  pass=$total_pass fail=$total_fail"
