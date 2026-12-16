/**
 * t_audio_tone.c — 播放侧纯逻辑 host 单测（audio_tone.c + audio_pcm.c 播放半部）
 *
 * 播放链路有三件事错了在真机上非常难归因：
 *   1. 单声道 → 2 声道交织展开写反/漏一路 → 「只有一侧喇叭响」或声音只有一半；
 *   2. 尾帧不补零 → 静态帧缓冲复用，上一帧的尾巴被当成这一帧播出去（周期性杂音）；
 *   3. 正弦表相位不跨帧连续 → 20ms 一帧拆开生成时每帧起点都回到相位 0，听感是
 *      「帧之间有咔哒声」或音高不对。
 * 这三件都是整数可精确对账的，所以全部在 host 上逐样本断言。
 */
#include "t.h"

#include "app_audio.h"

static void test_mono_to_stereo(void)
{
    t_begin("audio_pcm / 单声道→2声道交织");

    const int16_t in[4] = { 100, -200, 32767, -32768 };
    int16_t out[8] = { 0 };
    audio_pcm_mono_to_stereo(in, 4, out);
    t_eq_int(out[0], 100, "L 帧0");
    t_eq_int(out[1], 100, "R 帧0 与 L 同源");
    t_eq_int(out[2], -200, "L 帧1");
    t_eq_int(out[3], -200, "R 帧1");
    t_eq_int(out[4], 32767, "L 保留正峰");
    t_eq_int(out[5], 32767, "R 保留正峰");
    t_eq_int(out[6], -32768, "L 保留负峰");
    t_eq_int(out[7], -32768, "R 保留负峰");

    /* 0 帧不动输出（呼出方缓冲可能还是上帧数据，但本函数不该写任何东西） */
    int16_t keep[4] = { 11, 22, 33, 44 };
    audio_pcm_mono_to_stereo(in, 0, keep);
    t_eq_int(keep[0], 11, "0 帧不写 L");
    t_eq_int(keep[3], 44, "0 帧不写 R");

    /* NULL 防御：实时域里指针防御比断言重要（ASan/UBSan 会兜住解引用） */
    audio_pcm_mono_to_stereo(NULL, 4, out);
    audio_pcm_mono_to_stereo(in, 4, NULL);
    t_true(1, "NULL 入参不崩");
}

static void test_pack_frame(void)
{
    t_begin("audio_pcm / 定长 2 声道帧装配");

    int16_t mono[APP_AUDIO_FRAME_SAMPLES];
    for (size_t i = 0; i < APP_AUDIO_FRAME_SAMPLES; i++) {
        mono[i] = (int16_t)(i + 1);
    }

    int16_t out[APP_AUDIO_FRAME_SAMPLES_2CH];

    /* 满帧 320：消耗 320，首尾样本正确交织 */
    memset(out, 0x5A, sizeof(out));
    size_t got = audio_pcm_pack_frame_2ch(mono, APP_AUDIO_FRAME_SAMPLES, APP_AUDIO_FRAME_SAMPLES, out);
    t_eq_int((long)got, APP_AUDIO_FRAME_SAMPLES, "满帧返回 320");
    t_eq_int(out[0], 1, "满帧首 L");
    t_eq_int(out[1], 1, "满帧首 R");
    t_eq_int(out[APP_AUDIO_FRAME_SAMPLES_2CH - 2U], APP_AUDIO_FRAME_SAMPLES, "满帧末 L");
    t_eq_int(out[APP_AUDIO_FRAME_SAMPLES_2CH - 1U], APP_AUDIO_FRAME_SAMPLES, "满帧末 R");

    /* 尾帧 100：消耗 100，200..639 必须为 0（不能留上帧尾巴） */
    memset(out, 0x5A, sizeof(out));
    got = audio_pcm_pack_frame_2ch(mono, 100U, APP_AUDIO_FRAME_SAMPLES, out);
    t_eq_int((long)got, 100, "尾帧返回 100");
    t_eq_int(out[198], 100, "尾帧末 L");
    t_eq_int(out[199], 100, "尾帧末 R");
    t_eq_int(out[200], 0, "尾帧补零起点");
    t_eq_int(out[638], 0, "尾帧补零到末 L");
    t_eq_int(out[639], 0, "尾帧补零到末 R");

    /* avail 大于一帧：只消耗 320，不越界读 mono 后面（此缓冲只有 320 个样本） */
    got = audio_pcm_pack_frame_2ch(mono, 999999U, APP_AUDIO_FRAME_SAMPLES, out);
    t_eq_int((long)got, APP_AUDIO_FRAME_SAMPLES, "avail 超长按一帧截断");
    t_eq_int(out[638], APP_AUDIO_FRAME_SAMPLES, "avail 超长末样本");

    /* 0 样本：全零、返回 0 */
    memset(out, 0x5A, sizeof(out));
    got = audio_pcm_pack_frame_2ch(mono, 0U, APP_AUDIO_FRAME_SAMPLES, out);
    t_eq_int((long)got, 0, "0 样本返回 0");
    t_eq_int(out[0], 0, "0 样本首样本清零");
    t_eq_int(out[639], 0, "0 样本末样本清零");

    /* NULL mono：仍把整帧清零（不能把未初始化缓冲写进 I2S） */
    memset(out, 0x5A, sizeof(out));
    got = audio_pcm_pack_frame_2ch(NULL, 320U, APP_AUDIO_FRAME_SAMPLES, out);
    t_eq_int((long)got, 0, "NULL mono 返回 0");
    t_eq_int(out[0], 0, "NULL mono 首样本清零");
    t_eq_int(out[639], 0, "NULL mono 末样本清零");

    t_eq_int((long)audio_pcm_pack_frame_2ch(mono, 10U, 0U, out), 0, "frame_samples=0 返回 0");
    t_eq_int((long)audio_pcm_pack_frame_2ch(mono, 10U, 8U, NULL), 0, "out=NULL 返回 0");
}

static void test_tone_time(void)
{
    t_begin("audio_tone / 时长换算");

    t_eq_int((long)audio_tone_samples_for_ms(20U, 16000U), 320, "20ms@16k = 320");
    t_eq_int((long)audio_tone_samples_for_ms(300U, 16000U), 4800, "300ms@16k = 4800");
    t_eq_int((long)audio_tone_samples_for_ms(1000U, 16000U), 16000, "1s@16k = 16000");
    t_eq_int((long)audio_tone_samples_for_ms(60000U, 16000U), 960000, "60s@16k = 960000");
    t_eq_int((long)audio_tone_samples_for_ms(1U, 16000U), 16, "1ms@16k 向下取整 = 16");
    t_eq_int((long)audio_tone_samples_for_ms(0U, 16000U), 0, "0ms = 0");
    t_eq_int((long)audio_tone_samples_for_ms(20U, 0U), 0, "rate=0 = 0");
}

static void test_sine_mono(void)
{
    t_begin("audio_tone / 正弦单声道");

    /* 1kHz@16k：每样本进 4 个表点，16 点一个周期；期望值直接按 64 点表对齐 */
    int16_t buf[32];
    uint32_t phase = 0U;
    audio_tone_sine_mono(buf, 32U, &phase, 1000U, APP_AUDIO_RATE_HZ);
    static const int16_t k_1k_first16[16] = {
        0, 3061, 5657, 7391, 8000, 7391, 5657, 3061,
        0, -3061, -5657, -7391, -8000, -7391, -5657, -3061
    };
    for (size_t i = 0; i < 16U; i++) {
        if (buf[i] != k_1k_first16[i]) {
            t_eq_int(buf[i], k_1k_first16[i], "1kHz 前 16 点表值");
        } else {
            t_pass++;
        }
    }
    t_eq_int(phase, 0, "1kHz 32 样本（2 周期）后相位回 0");
    t_eq_int(buf[16], 0, "第二周期起点与第一周期一致");
    t_eq_int(buf[20], 8000, "第二周期峰值一致");

    /* 跨帧连续：拆成不整齐的块生成与一次生成逐样本一致（播放按 20ms 帧调用的核心保证） */
    int16_t whole[1000];
    int16_t chunked[1000];
    uint32_t ph_a = 0U;
    uint32_t ph_b = 0U;
    audio_tone_sine_mono(whole, 1000U, &ph_a, 440U, APP_AUDIO_RATE_HZ);
    const size_t cuts[] = { 1U, 7U, 319U, 320U, 321U, 32U };
    size_t pos = 0U;
    for (size_t c = 0; pos < 1000U; c++) {
        size_t n = cuts[c % (sizeof(cuts) / sizeof(cuts[0]))];
        if (n > 1000U - pos) {
            n = 1000U - pos;
        }
        audio_tone_sine_mono(chunked + pos, n, &ph_b, 440U, APP_AUDIO_RATE_HZ);
        pos += n;
    }
    int mismatch = 0;
    for (size_t i = 0; i < 1000U; i++) {
        if (whole[i] != chunked[i]) {
            mismatch++;
        }
    }
    t_eq_int(mismatch, 0, "分块生成与整段生成逐样本一致");
    t_true(ph_a == ph_b, "分块与整段终相位一致");
    t_true(ph_a != 0U, "440Hz 1000 样本未整周期，终相位非 0");

    /* 440Hz 1 秒：幅度不越界、上升过零 440 次（频率精度） */
    int16_t sec[16000];
    uint32_t ph = 0U;
    audio_tone_sine_mono(sec, 16000U, &ph, 440U, APP_AUDIO_RATE_HZ);
    int peak = 0;
    int rising = 0;
    for (size_t i = 0; i < 16000U; i++) {
        const int v = sec[i];
        const int a = (v < 0) ? -v : v;
        if (a > peak) {
            peak = a;
        }
        if (i > 0U && sec[i - 1U] <= 0 && v > 0) {
            rising++;
        }
    }
    t_eq_int(peak, APP_AUDIO_TONE_AMP, "440Hz 峰值 = 8000");
    t_eq_int(rising, 440, "440Hz 1s 上升过零 = 440 次");

    /* 相位 32 位回绕不丢精度：起点接近 2^32 时加一个步长应正确绕回 */
    uint32_t wrap_ph = 0xFFFFFF00U;
    int16_t one = 123;
    audio_tone_sine_mono(&one, 1U, &wrap_ph, 1000U, APP_AUDIO_RATE_HZ);
    t_eq_int(one, -784, "相位索引 63 → 表尾 -784");
    t_eq_int((long)wrap_ph, (long)(uint32_t)(0xFFFFFF00U + 0x10000000U), "相位自然回绕");

    /* freq=0：写静音且相位不变 */
    int16_t sil[4] = { 1, 2, 3, 4 };
    uint32_t keep_ph = 0x12345678U;
    audio_tone_sine_mono(sil, 4U, &keep_ph, 0U, APP_AUDIO_RATE_HZ);
    t_eq_int(sil[0], 0, "freq=0 首样本静音");
    t_eq_int(sil[3], 0, "freq=0 末样本静音");
    t_eq_int((long)keep_ph, (long)0x12345678U, "freq=0 不推进相位");

    /* 超上限频率钳到 rate/3：16000Hz 与 5333Hz 输出必须逐样本一致 */
    int16_t clamp_a[40];
    int16_t clamp_b[40];
    uint32_t ph_c = 0U;
    uint32_t ph_d = 0U;
    audio_tone_sine_mono(clamp_a, 40U, &ph_c, 16000U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_mono(clamp_b, 40U, &ph_d, APP_AUDIO_RATE_HZ / 3U, APP_AUDIO_RATE_HZ);
    int clamp_diff = 0;
    for (size_t i = 0; i < 40U; i++) {
        if (clamp_a[i] != clamp_b[i]) {
            clamp_diff++;
        }
    }
    t_eq_int(clamp_diff, 0, "超频钳到 rate/3");
    t_true(ph_c == ph_d, "钳位后终相位一致");

    /* NULL / 0 帧 / rate=0 防御（相位不被改动） */
    uint32_t guard = 0x55AA55AAU;
    audio_tone_sine_mono(NULL, 4U, &guard, 1000U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_mono(buf, 4U, NULL, 1000U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_mono(buf, 0U, &guard, 1000U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_mono(buf, 4U, &guard, 1000U, 0U);
    t_eq_int((long)guard, (long)0x55AA55AAU, "非法入参不改相位");
    t_true(1, "非法入参不崩");
}

static void test_sine_stereo(void)
{
    t_begin("audio_tone / 正弦双声道交织");

    int16_t mono[32];
    int16_t stereo[64];
    uint32_t ph_m = 0U;
    uint32_t ph_s = 0U;
    audio_tone_sine_mono(mono, 32U, &ph_m, 1000U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_stereo(stereo, 32U, &ph_s, 1000U, APP_AUDIO_RATE_HZ);

    int diff = 0;
    for (size_t i = 0; i < 32U; i++) {
        if (stereo[2U * i] != mono[i] || stereo[2U * i + 1U] != mono[i]) {
            diff++;
        }
    }
    t_eq_int(diff, 0, "stereo L/R 与 mono 逐样本一致");
    t_true(ph_s == ph_m, "stereo 与 mono 终相位一致");

    /* stereo 跨块连续：2×320 帧拼接 = 一次 640 帧（缓冲都是 2×帧数 个样本） */
    int16_t two_part[2U * 640U];
    int16_t full[2U * 640U];
    uint32_t ph_a = 0U;
    uint32_t ph_b = 0U;
    audio_tone_sine_stereo(two_part, 320U, &ph_a, 440U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_stereo(two_part + 320U * 2U, 320U, &ph_a, 440U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_stereo(full, 640U, &ph_b, 440U, APP_AUDIO_RATE_HZ);
    int mismatch = 0;
    for (size_t i = 0; i < 2U * 640U; i++) {
        if (two_part[i] != full[i]) {
            mismatch++;
        }
    }
    t_eq_int(mismatch, 0, "2×320 帧拼接与一次 640 帧逐样本一致");
    t_true(ph_a == ph_b, "两帧拼接终相位与整段一致");

    /* 0 帧不推进相位、不写输出 */
    uint32_t ph_hold = 0x10203040U;
    int16_t untouched[4] = { 7, 8, 9, 10 };
    audio_tone_sine_stereo(untouched, 0U, &ph_hold, 440U, APP_AUDIO_RATE_HZ);
    t_eq_int((long)ph_hold, (long)0x10203040U, "0 帧 stereo 不推进相位");
    t_eq_int(untouched[0], 7, "0 帧 stereo 不写输出");

    /* freq=0 stereo：64 个样本全 0，相位不变 */
    int16_t sil[8] = { 9, 9, 9, 9, 9, 9, 9, 9 };
    uint32_t keep = 0xCAFEBABEU;
    audio_tone_sine_stereo(sil, 4U, &keep, 0U, APP_AUDIO_RATE_HZ);
    int sil_nz = 0;
    for (size_t i = 0; i < 8U; i++) {
        if (sil[i] != 0) {
            sil_nz++;
        }
    }
    t_eq_int(sil_nz, 0, "freq=0 stereo 全零");
    t_eq_int((long)keep, (long)0xCAFEBABEU, "freq=0 stereo 相位不变");

    /* NULL 防御 */
    uint32_t guard = 0x0F0F0F0FU;
    audio_tone_sine_stereo(NULL, 4U, &guard, 1000U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_stereo(stereo, 4U, NULL, 1000U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_stereo(stereo, 0U, &guard, 1000U, APP_AUDIO_RATE_HZ);
    audio_tone_sine_stereo(stereo, 4U, &guard, 1000U, 0U);
    t_eq_int((long)guard, (long)0x0F0F0F0FU, "stereo 非法入参不改相位");
}

int main(void)
{
    test_mono_to_stereo();
    test_pack_frame();
    test_tone_time();
    test_sine_mono();
    test_sine_stereo();
    return t_summary();
}
