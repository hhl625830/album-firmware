/**
 * app_console.c — 开发用串口控制台实现
 *
 * 命令集刻意很小，只覆盖「不这么做就得改代码重烧」的四件事：
 *   wifi    写入 SSID / 密码（写 NVS，重启生效）
 *   url     查看 / 切换后端基址（立即生效，无需重启）
 *   net     一次性状态：online / paired / rssi / ip / base_url / sn
 *   pair    直接提交 6 位配对码，绕过屏幕键盘 —— 触摸链路还没调好时这是唯一可用的入口
 *   search  设备侧检索一句话，把「候选条 + 点选」整条路径跑通（不等麦克风）
 *   mic     麦克风自检：开关与电平。语音链路第一段（ES8389 → I2S → 环形缓冲）
 *           通不通只能看数字，靠「对着设备说话然后猜采到了没」是最贵的验证方式
 *   spk     扬声器自检：播正弦提示音（audio_out 任务 → I2S TX → ES8389 DAC → PA），
 *           另含 vol <0..100> / stop / stat。接线上板第一件事就是听 1kHz 响不响
 *   aec     回声抵消调参：stat 看当前档位/滤波长度/NLP，profile 切档写 NVS 重启生效。
 *           真机跑完按回声残留与 p95 决定是否切 strong/lite，不必改代码重烧
 *   voice   语音链路自检：stat 一次打全「静音四者是否同源」，say 用一句话跑通
 *           上行 → 检索 → 出图整条路（不等麦克风，也不花 ASR 的钱）
 *   tap     合成一次点击：候选条命中与点选取图不用手指也能回归
 *   swipe   合成一次横向滑动：翻页判据同上
 *   unbind  解绑（清 device_id / secret / token），用于反复验证配对
 *   reboot  重启
 *
 * 不做的事：不解析业务、不打印令牌正文（令牌是凭据，串口日志会被贴进群里）。
 */
#include "app_console.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "app_core.h"
#include "app_audio.h"
#include "app_net.h"
#include "app_touch.h"
#include "app_voice.h"
#include "afe_port.h"      /* AEC 档位查看/切换：真机跑完后不用改代码重烧 */
#include "app_pair_text.h" /* APP_PAIR_ST_* / APP_PAIR_RS_*：与屏幕文案同一套枚举 */
#include "cand_layout.h"   /* CAND_PANEL_W/H：与 display 画条、touch 命中共用同一对值 */
#include "app_cand.h"      /* app_cand_selecting()：cands 命令回执里报两态 */
#include "app_ble.h"       /* app_ble_drop_ack()：真机注入丢 ACK，验手机侧重传 */

static const char *TAG = "app_console";

#if CONFIG_APP_DEV_CONSOLE

#include "esp_console.h"
#include "esp_system.h"

/* pair_result_t → 人读文本。放这里而不是 app_net 里，是因为它只服务调试输出；
 * 屏幕上的文案另有唯一出处 app_pair_text.h。 */
static const char *result_name(pair_result_t r)
{
    switch (r) {
    case PAIR_RESULT_OK:            return "OK";
    case PAIR_RESULT_CODE_NOT_FOUND: return "CODE_NOT_FOUND";
    case PAIR_RESULT_CODE_USED:      return "CODE_USED";
    case PAIR_RESULT_CODE_EXPIRED:   return "CODE_EXPIRED";
    case PAIR_RESULT_RATE_LIMITED:   return "RATE_LIMITED";
    case PAIR_RESULT_NET:            return "NET";
    case PAIR_RESULT_MALFORMED:      return "MALFORMED";
    default:                         return "?";
    }
}

static int cmd_wifi(int argc, char **argv)
{
    if (argc < 2) {
        printf("用法: wifi <ssid> [密码]   （空密码=开放网络；重启后生效）\n");
        printf("      wifi clear          （清凭据，重启进 SoftAP 配网模式）\n");
        return 1;
    }
    if (strcmp(argv[1], "clear") == 0) {
        const app_err_t err = net_clear_wifi();
        printf("清 Wi-Fi 凭据 err=%d（重启后进配网模式）\n", (int)err);
        return (err == APP_OK) ? 0 : 1;
    }
    const char *psk = (argc >= 3) ? argv[2] : "";
    const app_err_t err = net_set_wifi(argv[1], psk);
    if (err != APP_OK) {
        printf("写入失败 err=%d（ssid 1~32 字节；密码 8~63 字节或留空）\n", (int)err);
        return 1;
    }
    printf("已写入 NVS: ssid=\"%s\" psk_len=%u\n输入 reboot 生效\n",
           argv[1], (unsigned)strlen(psk));
    return 0;
}

static int cmd_url(int argc, char **argv)
{
    if (argc < 2) {
        printf("base_url=%s\n", net_base_url());
        return 0;
    }
    const app_err_t err = net_set_base_url(argv[1]);
    if (err != APP_OK) {
        printf("设置失败 err=%d（须 http(s):// 开头且 <160 字节）\n", (int)err);
        return 1;
    }
    printf("base_url=%s（立即生效，已落 NVS）\n", net_base_url());
    return 0;
}

static int cmd_net(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    net_status_t st;
    if (net_status(&st) != APP_OK) {
        printf("状态读取失败\n");
        return 1;
    }
    printf("online=%d paired=%d time_valid=%d has_wifi=%d\n",
           (int)st.online, (int)st.paired, (int)st.time_valid, (int)st.has_wifi);
    printf("ip=%s rssi=%d\n", st.ip[0] ? st.ip : "-", (int)st.rssi);
    printf("sn=%s\n", st.sn[0] ? st.sn : "(mac 取不到)");
    printf("device_id=%s\n", st.device_id[0] ? st.device_id : "-");
    printf("base_url=%s\n", st.base_url);
    if (st.prov_active) {
        printf("prov=ACTIVE ap=%s open http://192.168.4.1/\n", st.ap_ssid);
    }
    return 0;
}

static int cmd_sn(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const char *sn = net_sn();
    printf("sn=%s len=%u\n", sn, (unsigned)strlen(sn));
    return sn[0] ? 0 : 1;
}

static int cmd_pair(int argc, char **argv)
{
    if (argc < 2) {
        printf("用法: pair <6位配对码>\n");
        return 1;
    }
    if (strlen(argv[1]) != PAIR_CODE_LEN) {
        printf("配对码必须是 %u 位数字\n", (unsigned)PAIR_CODE_LEN);
        return 1;
    }
    printf("claim 提交中（最长 15s）...\n");
    pair_result_t res = PAIR_RESULT_NET;
    const app_err_t err = net_claim(argv[1], NULL, &res);
    printf("claim err=%d result=%s\n", (int)err, result_name(res));
    if (res == PAIR_RESULT_OK) {
        printf("已绑定 device_id=%s\n", net_device_id());
        /* 与 app_pair 的 claim 成功路径一致：投 EV_PAIR_BOUND，让 ui_model 切场景、
         * photo 任务 kick、BLE 回收、2s 后重启——否则屏幕会永远卡在配对页。 */
        app_event_t ev = {0};
        ev.id = EV_PAIR_BOUND;
        (void)app_event_post(&ev);
        return 0;
    }
    return 1;
}

/**
 * 麦克风自检。
 *
 * 语音链路的第一段是「ES8389 → I2S → 环形缓冲」，这一段通不通只能靠数字：
 * 取到的是静音、是削顶、还是四路 slot 里错位的那一路，波形/电平看一眼就知道，
 * 而「对着设备喊一句然后猜采到了没」把所有情况都变成同一个结论。
 *
 * `mic level` 会独占环形缓冲 —— 验证是人的动作，不会与语音检索并发。
 */
static int cmd_mic(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        printf("voice_muted=%d mic=%s\n", (int)voice_is_muted(),
               audio_mic_enabled() ? "on" : "off");
        return 0;
    }

    /* 开关一律走 voice_set_muted()：静音状态的写者只能有一个（voice），
     * 控制台直接调 audio_mic_enable() 会造成「硬件开着、UI 说静音」这种双真相。 */
    if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0) {
        const bool      on  = (strcmp(argv[1], "on") == 0);
        const app_err_t err = voice_set_muted(!on);
        printf("mic %s err=%d voice_muted=%d mic=%s\n", on ? "on" : "off", (int)err,
               (int)voice_is_muted(), audio_mic_enabled() ? "on" : "off");
        return (err == APP_OK) ? 0 : 1;
    }

    if (strcmp(argv[1], "level") == 0) {
        int ms = (argc >= 3) ? atoi(argv[2]) : 1000;
        if (ms < 100) {
            ms = 100;
        }
        if (ms > 10000) {
            ms = 10000;
        }

        /* 本来静音就临时开，测完还原：不留下「控制台把它打开后忘了关」的状态，
         * 那会让「上电默认静音」这条契约在真机上悄悄失效 */
        const bool restore_mute = voice_is_muted();
        if (restore_mute) {
            const app_err_t err = voice_set_muted(false);
            if (err != APP_OK) {
                printf("开麦失败 err=%d\n", (int)err);
                return 1;
            }
        }

        int16_t   frame[APP_AUDIO_FRAME_SAMPLES_2CH];
        const int want = ms / (int)APP_AUDIO_FRAME_MS;

        /* 两路分开统计：采集是双麦交织的，把左右混在一起算会掩盖「只有一路在工作」
         * 这种情况 —— 混算时电平看起来正常，实际 AFE 拿到的是单麦 + 一路静音 */
        uint32_t peak[APP_AUDIO_CHANNELS]  = {0};
        uint64_t sumsq[APP_AUDIO_CHANNELS] = {0};
        uint32_t nsamp = 0;
        int      got_frames = 0;
        int      miss = 0;

        printf("采集 %dms（每 100ms 一行）...\n", want * (int)APP_AUDIO_FRAME_MS);
        for (int i = 0; i < want; i++) {
            size_t got = 0;
            if (audio_read_frame(frame, sizeof(frame) / sizeof(frame[0]), &got, 100) != APP_OK) {
                miss++;
                continue;
            }
            got_frames++;
            for (size_t k = 0; k < got; k++) {
                const int32_t  v = frame[k];
                const uint32_t a = (uint32_t)((v < 0) ? -v : v);
                const size_t   c = k % APP_AUDIO_CHANNELS;
                if (a > peak[c]) {
                    peak[c] = a;
                }
                sumsq[c] += (uint64_t)((int64_t)v * v);
            }
            nsamp += (uint32_t)(got / APP_AUDIO_CHANNELS);
            if (((i + 1) % 5) == 0) {
                uint32_t r0 = 0;
                uint32_t r1 = 0;
                if (nsamp > 0U) {
                    r0 = (uint32_t)sqrtf((float)((double)sumsq[0] / (double)nsamp));
                    r1 = (uint32_t)sqrtf((float)((double)sumsq[1] / (double)nsamp));
                }
                printf("  %4dms  L rms=%5u peak=%5u | R rms=%5u peak=%5u\n",
                       (i + 1) * (int)APP_AUDIO_FRAME_MS, (unsigned)r0, (unsigned)peak[0],
                       (unsigned)r1, (unsigned)peak[1]);
                for (size_t c = 0; c < APP_AUDIO_CHANNELS; c++) {
                    sumsq[c] = 0;
                    peak[c]  = 0;
                }
                nsamp = 0;
            }
        }
        printf("frames=%d miss=%d\n", got_frames, miss);

        if (restore_mute) {
            (void)voice_set_muted(true);
        }
        return (got_frames > 0) ? 0 : 1;
    }

    /* 通道扫描：用来确认每一路到底接了什么。真机实测过一件反直觉的事 ——
     * 单通道打开时电平只有 ~50，双通道打开时两路都 ~11400（同一声源），
     * 因为 ES8389 每帧送两个槽而 I2S 按单槽打开只截得到一半。
     * 所以「听起来很小」不一定是增益问题，可能是通道数不符。 */
    if (strcmp(argv[1], "chans") == 0) {
        const int ch = (argc >= 3) ? atoi(argv[2]) : (int)APP_AUDIO_MAX_CHANNEL;
        if (ch < 1 || ch > (int)APP_AUDIO_MAX_CHANNEL) {
            printf("通道数 1~%u\n", (unsigned)APP_AUDIO_MAX_CHANNEL);
            return 1;
        }
        int ms = (argc >= 4) ? atoi(argv[3]) : 1000;
        if (ms < 200) {
            ms = 200;
        }
        if (ms > 10000) {
            ms = 10000;
        }

        uint32_t        rms[APP_AUDIO_MAX_CHANNEL] = {0};
        const app_err_t err = audio_mic_scan((uint8_t)ch, (uint32_t)ms, rms);
        printf("scan ch=%d %dms err=%d\n", ch, ms, (int)err);
        if (err == APP_OK) {
            for (int c = 0; c < ch; c++) {
                printf("  ch%d rms=%5u\n", c, (unsigned)rms[c]);
            }
        }
        return (err == APP_OK) ? 0 : 1;
    }

    printf("用法: mic [status|on|off|level [ms]|chans [n] [ms]]\n");
    return 1;
}

/**
 * `voice stat` — 一次打全语音域的可观测状态。
 *
 * 存在的理由：静音这件事有四个载体（意图 / 硬件 / 运行时快照 / AFE 是否在跑），
 * 而用户报的那句「喊它没反应」在任何单一载体上都看不出问题 —— 只能四个一起看。
 * 另外把**角标矩形**打出来：配合 `tap <x> <y>` 就能不用手指验「点角标切静音」。
 */
static void voice_print_stat(void)
{
    voice_status_t vs;
    memset(&vs, 0, sizeof(vs));
    const app_err_t err = voice_status(&vs);

    static const char *kState[] = { "IDLE", "LISTENING", "RECORDING", "BUSY", "HOLD" };
    const char *st = (vs.state < (uint8_t)(sizeof(kState) / sizeof(kState[0])))
                         ? kState[vs.state] : "?";

    printf("voice err=%d started=%d muted=%d mic=%s state_muted=%d mic_fault=%d auto_muted=%d\n",
           (int)err, (int)vs.started, (int)vs.muted, vs.mic_enabled ? "on" : "off",
           (int)vs.state_muted, (int)vs.mic_fault, (int)vs.auto_muted);
    printf("  sm=%s rec=%uB/%ums speech=%ums silent=%ums buf=%u(%s) aec=%s\n", st,
           (unsigned)vs.rec_bytes, (unsigned)vs.rec_ms, (unsigned)vs.speech_ms,
           (unsigned)vs.silent_ms, (unsigned)vs.buf_cap, vs.buf_ok ? "ok" : "missing",
           vs.aec ? "on" : "off");

    /* 四者同源判定。这不是"再多打一行"，而是把**这一条**契约变成可执行的自检：
     * 意图（muted）与硬件（mic）必须相反；快照（state_muted）必须等于意图。
     * 三者任一不等就是有写者绕过了 app_state_set_muted / voice_set_muted。 */
    const bool consistent = (vs.muted == vs.state_muted) && (vs.mic_enabled != vs.muted);
    printf("  consistent=%s  (muted==state_muted && mic!=muted)\n",
           consistent ? "YES" : "NO ← 有写者绕过了 voice_set_muted");

    const cand_rect_t br = ui_mic_badge_rect(CAND_PANEL_W, CAND_PANEL_H);
    printf("  badge=(%d,%d,%dx%d) hint=横条文案见 DISP_STR_MUTE；tap %d %d 可切静音\n",
           (int)br.x, (int)br.y, (int)br.w, (int)br.h,
           (int)(br.x + br.w / 2), (int)(br.y + br.h / 2));

    app_state_t sst;
    if (app_state_get(&sst) == APP_OK) {
        printf("  counters wake=%u ignored=%u asr_empty=%u asr_ms_sum=%u search_ms_sum=%u "
               "e2e_ms_sum=%u e2e_n=%u\n",
               (unsigned)sst.counter[STATE_COUNTER_WAKE],
               (unsigned)sst.counter[STATE_COUNTER_WAKE_IGNORED_BUSY],
               (unsigned)sst.counter[STATE_COUNTER_ASR_EMPTY],
               (unsigned)sst.counter[STATE_COUNTER_ASR_MS_SUM],
               (unsigned)sst.counter[STATE_COUNTER_SEARCH_MS_SUM],
               (unsigned)sst.counter[STATE_COUNTER_E2E_MS_SUM],
               (unsigned)sst.counter[STATE_COUNTER_E2E_N]);
        printf("  scene=%u net_up=%d paired=%d online=%d\n", (unsigned)sst.scene,
               (int)sst.net_up, (int)net_is_paired(), (int)net_is_online());
    }
}

/**
 * spk — 扬声器（DAC 播放）自检。
 *
 * 走真实链路：audio_play_tone() → audio_out 任务（核1 prio21）→ BSP audio_dac →
 * I2S TX → ES8389 DAC → PA(GPIO7)。不是绕过任务直接写 I2S —— 否则测不到 20ms 帧节拍
 * 与 AEC 同源回采（播放期间麦保持开启，`voice stat` 的 aec=on 可核对）。
 *
 * 命令形态：
 *   spk [freq_hz] [ms]   播放提示音（默认 1000Hz 300ms；阻塞到播完）
 *   spk vol <0..100>     设音量（播放中立即生效）
 *   spk stop             叫停当前播放（另一任务/调用路径正在播时才有意义）
 *   spk stat             打印 DAC 就绪/播放中/音量/麦克风状态
 */
static int cmd_spk(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "stat") == 0) {
        printf("dac_ready=%d playing=%d vol=%u mic=%s\n", (int)audio_dac_ready(),
               (int)audio_play_active(), (unsigned)audio_get_volume(),
               audio_mic_enabled() ? "on" : "off");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "stop") == 0) {
        const app_err_t err = audio_play_stop();
        printf("spk stop err=%d playing=%d\n", (int)err, (int)audio_play_active());
        return (err == APP_OK) ? 0 : 1;
    }
    if (argc >= 3 && strcmp(argv[1], "vol") == 0) {
        const int v = atoi(argv[2]);
        if (v < 0 || v > 100) {
            printf("音量 0..100\n");
            return 1;
        }
        const app_err_t err = audio_set_volume((uint8_t)v);
        printf("vol=%u err=%d\n", (unsigned)audio_get_volume(), (int)err);
        return (err == APP_OK) ? 0 : 1;
    }

    int freq = 1000;
    int ms = 300;
    if (argc >= 2) {
        freq = atoi(argv[1]);
    }
    if (argc >= 3) {
        ms = atoi(argv[2]);
    }
    if (freq < 1 || freq > (int)APP_AUDIO_TONE_MAX_HZ || ms < 1 || ms > 5000) {
        printf("用法: spk [freq_hz 1..%u] [ms 1..5000] | spk vol <0..100> | spk stop | spk stat\n",
               (unsigned)APP_AUDIO_TONE_MAX_HZ);
        return 1;
    }
    printf("播放 %dHz %dms（dac_ready=%d vol=%u）...\n", freq, ms, (int)audio_dac_ready(),
           (unsigned)audio_get_volume());
    fflush(stdout);
    const app_err_t err = audio_play_tone((uint32_t)freq, (uint32_t)ms, 0U);
    printf("spk err=%d\n", (int)err);
    return (err == APP_OK) ? 0 : 1;
}

/**
 * aec stat              查看本次开机生效的 AEC 档位与参数
 * aec profile <name>    切档并写 NVS，重启生效（AFE 只在开机建一次，运行中重建会打断 feed/fetch）
 *   name: default/balanced/0（4 段 128ms AGGR）、strong/1（6 段 192ms VERYAGGR）、
 *         lite/2（3 段 96ms NORMAL）
 */
static int cmd_aec(int argc, char **argv)
{
    const aec_profile_t active = afe_port_aec_profile_get();
    const aec_tuning_t  tuning = afe_port_aec_tuning_get();
    if (argc < 2 || strcmp(argv[1], "stat") == 0) {
        printf("aec=%d profile=%s filter=%u nlp=%u chunk=%u（切档：aec profile strong|lite|default，重启生效）\n",
               (int)afe_port_aec_enabled(), aec_profile_name(active),
               (unsigned)tuning.filter_length, (unsigned)tuning.nlp_level,
               (unsigned)afe_port_chunk_samples());
        return 0;
    }
    if (strcmp(argv[1], "profile") == 0 && argc >= 3) {
        const aec_profile_t want = aec_profile_parse(argv[2], AEC_PROFILE_COUNT);
        if (want == AEC_PROFILE_COUNT) {
            printf("用法: aec profile default|strong|lite（或 0|1|2）\n");
            return 1;
        }
        const app_err_t err = afe_port_aec_profile_set(want);
        printf("saved=%s err=%d reboot=required（当前生效仍是 %s）\n",
               aec_profile_name(want), (int)err, aec_profile_name(active));
        return (err == APP_OK) ? 0 : 1;
    }
    printf("用法: aec [stat | profile <default|strong|lite>]\n");
    return 1;
}

static int cmd_voice(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "stat") == 0) {
        voice_print_stat();
        return 0;
    }

    if (strcmp(argv[1], "say") == 0) {
        if (argc < 3) {
            printf("用法: voice say <一句话>   （走文字入口：等价于说同一句话，不花 ASR 的钱）\n");
            return 1;
        }
        char   text[256];
        size_t o = 0;
        text[0] = '\0';
        for (int i = 2; i < argc; i++) {
            const int n = snprintf(text + o, sizeof(text) - o, "%s%s", (i > 2) ? " " : "", argv[i]);
            if (n <= 0 || (size_t)n >= sizeof(text) - o) {
                printf("语句过长（上限 255 字节）\n");
                return 1;
            }
            o += (size_t)n;
        }
        const app_err_t err = voice_submit_text(text);
        printf("voice say err=%d（offline=%d paired=%d）\n", (int)err, (int)net_is_online(),
               (int)net_is_paired());
        return (err == APP_OK) ? 0 : 1;
    }

    printf("用法: voice [stat | say <一句话>]\n");
    return 1;
}

/**
 * cands [n] — 注入 n 张假候选（默认 3）。
 *
 * 存在的理由：候选条只在「后端返回 ≥2 张」时出现，而条子的布局、点选退场、
 * 轻触召回、闲置 20s 回收这四件事，全都没法在没有后端、或家里照片不够时验证。
 *
 * 走的是 app_search_publish_result —— 与真实检索结果**完全同一条**解析与订阅路径
 * （JSON 编码 → EV_SEARCH_RESULT → app_cand 解析入库 → 自动进入选择态），
 * 不是绕过链路的「假渲染」。唯一假的是 asset_id，所以格子会停在空卡片上：
 * 缩略图下不来（下载会 404），但条子几何、命中、两态全都能验。
 */
static int cmd_cands(int argc, char **argv)
{
    unsigned n = 3;
    if (argc >= 2) {
        const int v = atoi(argv[1]);
        if (v < 0 || v > APP_SEARCH_MAX) {
            printf("张数 0..%d（0=清空候选）\n", APP_SEARCH_MAX);
            return 1;
        }
        n = (unsigned)v;
    }

    app_search_result_t r;
    memset(&r, 0, sizeof(r));
    r.count = (uint8_t)n;
    for (uint8_t i = 0; i < r.count; i++) {
        snprintf(r.asset_id[i], sizeof(r.asset_id[i]),
                 "00000000-dead-4000-8000-%012u", (unsigned)i);
    }

    /* 先 START 再结果：与 cmd_search 同理，反过来「正在查找」会晚一步亮 */
    (void)app_search_publish_start();
    const app_err_t err = app_search_publish_result(&r);
    if (err != APP_OK) {
        printf("事件投递失败 err=%d（句柄池满，稍后重试）\n", (int)err);
        return 1;
    }
    printf("注入 count=%u。接下来可验：tap <x> <y> 点选退场 / tap 照片区召回 / 闲置 20s 自动退场\n",
           (unsigned)r.count);
    return 0;
}

static int cmd_search(int argc, char **argv)
{
    if (argc < 2) {
        printf("用法: search <关键词> [更多词...]   （走设备侧检索，等价于说一句话）\n");
        return 1;
    }

    /* 多个参数拼回一句：串口上不值得为带空格的句子教用户记引号规则 */
    char   text[256];
    size_t o = 0;
    text[0] = '\0';
    for (int i = 1; i < argc; i++) {
        const int n = snprintf(text + o, sizeof(text) - o, "%s%s", (i > 1) ? " " : "", argv[i]);
        if (n <= 0 || (size_t)n >= sizeof(text) - o) {
            printf("关键词过长（上限 255 字节）\n");
            return 1;
        }
        o += (size_t)n;
    }

    /* 先发 START 再发结果：候选表与场景都靠这条事件复位。
     * 反过来做的话，「正在查找」会在结果到达之后才亮起来。 */
    (void)app_search_publish_start();

    app_search_result_t r;
    memset(&r, 0, sizeof(r));
    const app_err_t err = net_search(text, APP_SEARCH_MAX, "text", &r);

    if (err == APP_ERR_NOT_FOUND) {
        (void)app_search_publish_not_found();
        printf("没有匹配：「%s」\n", text);
        return 0;
    }
    if (err != APP_OK) {
        printf("检索失败 err=%d（offline=%d paired=%d）\n", (int)err,
               (int)net_is_online(), (int)net_is_paired());
        return 1;
    }

    const app_err_t perr = app_search_publish_result(&r);
    if (perr != APP_OK) {
        /* 句柄池 4 槽：并发检索把槽占满时才会到这里。不静默 —— 屏上会停在「正在查找」 */
        printf("事件投递失败 err=%d（句柄池满，稍后重试）\n", (int)perr);
        return 1;
    }

    printf("count=%u degraded=%u\n", (unsigned)r.count,
           (unsigned)((r.flags & APP_SEARCH_FLAG_DEGRADED) ? 1U : 0U));
    for (uint8_t i = 0; i < r.count; i++) {
        printf("  [%u] %s\n", (unsigned)i, r.asset_id[i]);
    }
    return 0;
}

/**
 * 合成一次手势（tap / swipe）。
 *
 * 为什么控制台要管触摸：候选条与翻页的判据在 touch_policy 里，而验证它需要
 * 「按下 → 抬起」的一对坐标。没有这入口时，任何一次回归都得靠手指点，
 * 也就意味着夜间改完代码没法自测 —— 只能等人在设备前面。
 *
 * 走的是**真实入口** touch_handle_gesture()，不是绕过判据直接发事件：
 * 这样测到的就是用户手指会走的那条路（含场景判断、几何命中、页码迁移）。
 */
static int cmd_tap(int argc, char **argv)
{
    if (argc < 3) {
        printf("用法: tap <x> <y>   （按下点=抬起点，走真实手势入口）\n");
        return 1;
    }
    const int x = atoi(argv[1]);
    const int y = atoi(argv[2]);
    const app_err_t err = touch_handle_gesture((int16_t)x, (int16_t)y, (int16_t)x, (int16_t)y);
    printf("tap x=%d y=%d err=%d\n", x, y, (int)err);
    return (err == APP_OK) ? 0 : 1;
}

static int cmd_swipe(int argc, char **argv)
{
    if (argc < 5) {
        printf("用法: swipe <x0> <y0> <x1> <y1>   （翻页：横向位移 ≥48px）\n");
        return 1;
    }
    const int x0 = atoi(argv[1]);
    const int y0 = atoi(argv[2]);
    const int x1 = atoi(argv[3]);
    const int y1 = atoi(argv[4]);
    const app_err_t err = touch_handle_gesture((int16_t)x0, (int16_t)y0, (int16_t)x1, (int16_t)y1);
    printf("swipe %d,%d -> %d,%d err=%d\n", x0, y0, x1, y1, (int)err);
    return (err == APP_OK) ? 0 : 1;
}

/**
 * 合成一次长按的**结果**（弹确认框）。
 *
 * 为什么不合成"按住 3 秒"：长按判据在 app_touch 的 indev 回调里，
 * 依赖真实的按下时刻；台面上造一个假时间戳只能测到判据本身（那已经有 host 单测），
 * 测不到"按下 → 提示 → 弹窗"这条链的时延。所以这条命令只把链路末端打开，
 * 用来在没有手指按屏时验证弹窗渲染与按钮命中。
 */
static int cmd_hold(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    app_event_t ev = {0};
    ev.id = EV_UI_UNBIND_ASK;
    const app_err_t err = app_event_post(&ev);
    printf("hold ask err=%d（应弹出「解除绑定？」）\n", (int)err);
    return (err == APP_OK) ? 0 : 1;
}

static int cmd_bound(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    /* 合成「配对成功」。存在的理由：真实配对要先在小程序里拿一次会话码，没有手机
     * 就复现不了「配对完成 → 回收蓝牙 → 重启」这条收尾路径，而它恰恰是唯一会
     * 主动重启设备的分支（写错就是重启循环）。
     * 注意：它只投事件、不写凭据 —— 设备重启后仍是未绑定态，属于自检工具。 */
    app_event_t ev = {0};
    ev.id = EV_PAIR_BOUND;
    const app_err_t err = app_event_post(&ev);
    printf("pair bound err=%d（应显示「配对成功」并在 %d ms 后重启）\n", (int)err, 2000);
    return (err == APP_OK) ? 0 : 1;
}

/**
 * pairui [数字串] — 预览配对页排版（**只投事件，不写凭据、不联网**）。
 *
 * 存在的理由：配对页只在未绑定的拆箱阶段出现。设备一旦配对成功，这辈子都不会
 * 再画这一页 —— 于是「码格重叠」「输进去看不到数字」这类纯排版问题只能靠解绑
 * 复现，而解绑又要求重新走一遍配对。有了它，改完布局就能立刻看效果。
 *
 * 参数是 0~6 位数字（不给就是空态）。事件走的是和真按键完全相同的 EV_PAIR_PROGRESS，
 * 所以它验证的是真实渲染路径，不是另画一套假界面。
 */
static int cmd_pairui(int argc, char **argv)
{
    char    code[PAIR_CODE_LEN + 1];
    uint8_t len = 0;

    if (argc >= 2) {
        for (const char *p = argv[1]; *p != '\0' && len < PAIR_CODE_LEN; p++) {
            if (*p < '0' || *p > '9') {
                printf("只接受 0~9，最多 %d 位\n", (int)PAIR_CODE_LEN);
                return 1;
            }
            code[len++] = *p;
        }
    }
    code[len] = '\0';

    app_event_t ev = {0};
    ev.id  = EV_PAIR_PROGRESS;
    ev.len = (uint16_t)(3 + len);
    /* TYPING / IDLE 只影响键盘是否置灰，与格子里画什么无关 */
    ev.p.raw[0] = (len == 0) ? (uint8_t)APP_PAIR_ST_IDLE : (uint8_t)APP_PAIR_ST_TYPING;
    ev.p.raw[1] = len;
    ev.p.raw[2] = (uint8_t)APP_PAIR_RS_OK;
    for (uint8_t i = 0; i < len; i++) {
        ev.p.raw[3 + i] = (uint8_t)code[i];
    }

    const app_err_t err = app_event_post(&ev);
    printf("pairui \"%s\" err=%d（应显示 %u 个数字格；返回照片页用 photo 命令）\n",
           code, (int)err, (unsigned)len);
    return (err == APP_OK) ? 0 : 1;
}

/** photo — 从配对页预览退回照片场景（只切屏，不触发轮询/语音） */
static int cmd_photo(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    app_event_t ev = {0};
    ev.id  = EV_UI_DEBUG_SCENE;
    ev.len = 1;
    ev.p.raw[0] = (uint8_t)SCENE_PHOTO;
    const app_err_t err = app_event_post(&ev);
    printf("photo err=%d（应回到照片页）\n", (int)err);
    return (err == APP_OK) ? 0 : 1;
}

static int cmd_unbind(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const app_err_t err = net_clear_credentials();
    printf("已清除凭据 err=%d，输入 reboot 后回到配对页\n", (int)err);
    return (err == APP_OK) ? 0 : 1;
}

/**
 * 诊断：丢一次分片 ACK，验证手机侧「超时→重传→DUP 收敛」。
 * 真机上人为把手机拿远只会整段断链（走 closeAckSession 全清、整包重来），
 * 根本进不到逐片重传路径 —— 精确丢一片只能从固件侧注入。
 */
static int cmd_ble(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "ackdrop") == 0) {
        if (strcmp(argv[2], "off") == 0) {
            app_ble_drop_ack(-1);
            printf("ackdrop off（已取消）\n");
            return 0;
        }
        const int seq = atoi(argv[2]);
        if (seq < 0 || seq > 255) {
            printf("seq 必须在 0~255\n");
            return 1;
        }
        app_ble_drop_ack(seq);
        printf("ackdrop seq=%d：下一次该片 ACK 不发（一次生效）\n", seq);
        return 0;
    }
    printf("用法: ble ackdrop <seq|off>   （丢一次分片 ACK，验证手机侧重传）\n");
    return 1;
}

static int cmd_reboot(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("重启中...\n");
    fflush(stdout);
    esp_restart();
    return 0;
}

static const esp_console_cmd_t s_cmds[] = {
    { .command = "wifi",   .help = "写 Wi-Fi 凭据到 NVS（重启生效）", .func = cmd_wifi },
    { .command = "url",    .help = "查看/设置后端基址（立即生效）",   .func = cmd_url },
    { .command = "net",    .help = "联网与配对状态",                 .func = cmd_net },
    { .command = "sn",     .help = "本机序列号",                     .func = cmd_sn },
    { .command = "pair",   .help = "直接提交 6 位配对码",            .func = cmd_pair },
    { .command = "search", .help = "设备侧检索（等价于说一句话）",    .func = cmd_search },
    { .command = "cands",  .help = "注入 N 张假候选（验证候选条与两态）", .func = cmd_cands },
    { .command = "mic",    .help = "麦克风自检：status/on/off/level", .func = cmd_mic },
    { .command = "spk",    .help = "扬声器自检：spk [freq] [ms] / vol / stop / stat", .func = cmd_spk },
    { .command = "aec",    .help = "AEC 调参：aec stat / aec profile <default|strong|lite>（重启生效）", .func = cmd_aec },
    { .command = "voice",  .help = "语音链路自检：stat / say <一句话>", .func = cmd_voice },
    { .command = "tap",    .help = "合成一次点击（验证候选条命中）",  .func = cmd_tap },
    { .command = "swipe",  .help = "合成一次滑动（验证翻页）",        .func = cmd_swipe },
    { .command = "unbind", .help = "清除设备凭据（解绑）",            .func = cmd_unbind },
    { .command = "hold",   .help = "合成一次长按（验证解绑弹窗）",    .func = cmd_hold },
    { .command = "bound",  .help = "合成一次配对成功（验证回收重启）", .func = cmd_bound },
    { .command = "pairui", .help = "预览配对页排版：pairui [6位数字]", .func = cmd_pairui },
    { .command = "photo",  .help = "从配对页预览退回照片",            .func = cmd_photo },
    { .command = "ble",    .help = "BLE 诊断：ackdrop <seq|off> 丢一次分片 ACK", .func = cmd_ble },
    { .command = "reboot", .help = "重启",                           .func = cmd_reboot },
};

app_err_t console_init(void)
{
    esp_console_repl_t *repl = NULL;

    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "album>";
    rc.max_cmdline_length = 160;
    rc.task_stack_size = 5120;   /* linenoise 自身的缓冲 + printf 格式化余量 */
    rc.task_priority = 1;        /* 低于任务表里所有业务任务（最低 ota=2） */
    rc.task_core_id = 0;         /* 非实时域统一在核 0 */
    rc.max_history_len = 32;     /* 只存在 RAM：linenoise 对 len<1 直接返回失败，不能填 0 */
    rc.history_save_path = NULL; /* 不做历史持久化：不想为它挂一个文件系统 */

    esp_console_dev_uart_config_t hw = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    hw.channel = 0;
    hw.baud_rate = 115200;

    esp_err_t err = esp_console_new_repl_uart(&hw, &rc, &repl);
    if (err != ESP_OK) {
        APP_LOGE(TAG, "repl_fail", "err=%d", (int)err);
        return APP_ERR_INVALID_STATE;
    }

    (void)esp_console_register_help_command();
    for (size_t i = 0; i < sizeof(s_cmds) / sizeof(s_cmds[0]); i++) {
        err = esp_console_cmd_register(&s_cmds[i]);
        if (err != ESP_OK) {
            APP_LOGE(TAG, "cmd_fail", "name=%s err=%d", s_cmds[i].command, (int)err);
            return APP_ERR_INVALID_STATE;
        }
    }

    err = esp_console_start_repl(repl);
    if (err != ESP_OK) {
        APP_LOGE(TAG, "start_fail", "err=%d", (int)err);
        return APP_ERR_INVALID_STATE;
    }

    APP_LOGI(TAG, "repl_ready", "port=uart0 cmds=%u", (unsigned)(sizeof(s_cmds) / sizeof(s_cmds[0])));
    return APP_OK;
}

#else /* !CONFIG_APP_DEV_CONSOLE */

app_err_t console_init(void)
{
    APP_LOGW(TAG, "disabled", "reason=config");
    return APP_ERR_NOT_SUPPORTED;
}

#endif
