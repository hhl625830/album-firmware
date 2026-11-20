/**
 * t_voice_pcm.c — 降混（采集层）与 carry 累加器（语音层）的 host 单测
 *
 * 一个用例文件覆盖两个组件的纯逻辑，因为它们本来就是一条流水线上的相邻两段：
 *   采集帧 2×320 → audio_pcm_downmix() → 单声道 320 → voice_carry_push() → AFE 512。
 * 分开写会各自漏掉「接缝处」的问题（降混后样本数不对 / carry 按错误的帧长重排）。
 *
 * 为什么这两个东西必须 host 测：
 *   - 降混选错一路的表现是「能唤醒但远场差」，真机上只能靠人站着换个位置试，不可复现；
 *   - carry 算错的表现是「每 160ms 丢 40ms 音频」，听感上是「词尾被吃掉一个字」，
 *     而用例能把 1000 帧 × 320 样本逐样本对账，一眼看出是丢帧还是错位。
 */
#include "t.h"

#include "app_audio.h"
#include "voice_pcm.h"

/** 造一个可复算的序列：既能查「值对不对」（序列守恒），也能查「数量对不对」（样本守恒） */
static int16_t seq_at(size_t idx)
{
    return (int16_t)((int)((idx * 37U) % 20000U) - 10000);
}

static void test_downmix(void)
{
    t_begin("audio_pcm / 降混");

    /* 3 种模式各 4 条：值、符号、边界、非法枚举 */
    int16_t in[8] = { 100, -100, 200, -200, 32767, -32768, -32768, -32768 };

    int16_t out0[4] = { 0 };
    audio_pcm_downmix(in, 4, APP_AUDIO_MONO_SLOT0, out0);
    t_eq_int(out0[0], 100, "slot0 取偶数下标");
    t_eq_int(out0[1], 200, "slot0 第 2 帧");
    t_eq_int(out0[2], 32767, "slot0 保留正峰");
    t_eq_int(out0[3], -32768, "slot0 保留负峰");

    int16_t out1[4] = { 0 };
    audio_pcm_downmix(in, 4, APP_AUDIO_MONO_SLOT1, out1);
    t_eq_int(out1[0], -100, "slot1 取奇数下标");
    t_eq_int(out1[1], -200, "slot1 第 2 帧");
    t_eq_int(out1[2], -32768, "slot1 保留负峰");
    t_eq_int(out1[3], -32768, "slot1 末帧");

    int16_t outa[4] = { 0 };
    audio_pcm_downmix(in, 4, APP_AUDIO_MONO_AVG, outa);
    t_eq_int(outa[0], 0, "avg 对称相消");
    t_eq_int(outa[1], 0, "avg 第 2 帧相消");
    t_eq_int(outa[2], 0, "avg 正负峰相消");
    /* 两个 -32768 相加若在 int16 里做会溢出成 0/-1，这里必须是 -32768 */
    t_eq_int(outa[3], -32768, "avg 双负峰不溢出");

    int16_t outi[2] = { 0 };
    audio_pcm_downmix(in, 2, 99U, outi);
    t_eq_int(outi[0], 100, "非法枚举退化为 slot0");
    t_eq_int(outi[1], 200, "非法枚举第 2 帧");

    /* 两路不相关（真实双麦的典型情形）：平均后幅度约为单路的一半，不该被放大 */
    const int16_t in2[4] = { 1000, 0, 0, 1000 };
    int16_t out2[2] = { 0 };
    audio_pcm_downmix(in2, 2, APP_AUDIO_MONO_AVG, out2);
    t_eq_int(out2[0], 500, "avg 一路静音时取半幅");
    t_eq_int(out2[1], 500, "avg 另一路静音时同样半幅");

    /* 就地降混：输出与输入重叠必须正确（这条保护 hot path 不做第二次 640B 拷贝） */
    int16_t inplace[8] = { 1, 101, 2, 102, 3, 103, 4, 104 };
    audio_pcm_downmix(inplace, 4, APP_AUDIO_MONO_SLOT1, inplace);
    t_eq_int(inplace[0], 101, "就地降混第 1 个");
    t_eq_int(inplace[1], 102, "就地降混第 2 个");
    t_eq_int(inplace[2], 103, "就地降混第 3 个");
    t_eq_int(inplace[3], 104, "就地降混第 4 个");

    /* 默认宏必须是一个已知值（改 Q1 时不会误填成 7） */
    t_true(APP_AUDIO_MONO_SLOT == APP_AUDIO_MONO_SLOT0 || APP_AUDIO_MONO_SLOT == APP_AUDIO_MONO_SLOT1 ||
               APP_AUDIO_MONO_SLOT == APP_AUDIO_MONO_AVG,
           "APP_AUDIO_MONO_SLOT 取值合法");

    /* 空输入不得崩（ASan 会抓） */
    audio_pcm_downmix(NULL, 4, APP_AUDIO_MONO_SLOT0, out0);
    audio_pcm_downmix(in, 0, APP_AUDIO_MONO_SLOT0, out0);
    t_true(1, "空输入安全返回");
}

static void test_rms(void)
{
    t_begin("voice_pcm / rms");

    const int16_t flat[8] = { 100, -100, 100, -100, 100, -100, 100, -100 };
    t_eq_int((long)voice_rms(flat, 8), 100, "方波 rms = 幅度");
    t_eq_int((long)voice_rms(flat, 0), 0, "空输入 rms = 0");
    t_eq_int((long)voice_rms(NULL, 8), 0, "空指针 rms = 0");

    const int16_t full[2] = { 32767, -32768 };
    const uint32_t r = voice_rms(full, 2);
    t_true(r >= 32767U && r <= 32768U, "满幅 rms 接近 32768（uint64 累加不溢出）");
}

static void test_carry_steady(void)
{
    t_begin("voice_pcm / carry 稳态");

    /* chunk = 512（16k mono 的 AFE 帧长），采集帧 320（20ms）。
     * 320 与 512 的最小公倍数是 2560：8 帧进、5 帧出，160ms 恰好闭合。 */
    const size_t chunk = 512U;
    voice_carry_t c;
    voice_carry_reset(&c);

    t_eq_int((long)c.n, 0, "reset 后无残留");

    int16_t frame[320];
    size_t produced = 0U;
    size_t bad      = 0U;
    size_t pushes_with_2 = 0U;

    for (size_t f = 0; f < 1000U; f++) {
        for (size_t i = 0; i < 320U; i++) {
            frame[i] = seq_at(f * 320U + i);
        }
        size_t ready = voice_carry_push(&c, frame, 320U, chunk);
        if (ready >= 2U) {
            pushes_with_2++;
        }
        while (ready > 0U) {
            const int16_t *head = voice_carry_head(&c);
            for (size_t j = 0; j < chunk; j++) {
                if (head[j] != seq_at(produced + j)) {
                    bad++;
                }
            }
            produced += chunk;
            voice_carry_consume(&c, chunk);
            ready--;
        }
    }

    t_eq_int((long)bad, 0, "序列守恒：喂出去的 625 帧逐样本等于输入序列");
    t_eq_int((long)produced, 1000L * 320L, "样本守恒：1000×320 全部喂出，零丢零重");
    t_eq_int((long)c.n, 0, "结束时无残留（320000 = 625×512 整除）");
    t_eq_int((long)pushes_with_2, 0, "稳态每次最多攒够 1 帧（不会一次吐出 2 帧）");
}

static void test_carry_edges(void)
{
    t_begin("voice_pcm / carry 边界");

    voice_carry_t c;
    voice_carry_reset(&c);

    int16_t frame[320];
    for (size_t i = 0; i < 320U; i++) {
        frame[i] = seq_at(i);
    }

    t_eq_int((long)voice_carry_push(&c, frame, 320U, 512U), 0, "320 < 512 不喂");
    t_eq_int((long)c.n, 320, "carry 记 320");
    t_eq_int((long)voice_carry_push(&c, frame, 320U, 512U), 1, "再 320 → 凑够 1 帧");
    t_eq_int((long)c.n, 640, "push 后 carry 记 640");
    voice_carry_consume(&c, 512U);
    t_eq_int((long)c.n, 128, "consume 后剩 128");

    /* 小 chunk 一次吐出多帧：256 时 640 样本 → 2 帧 */
    voice_carry_reset(&c);
    (void)voice_carry_push(&c, frame, 320U, 256U);
    t_eq_int((long)voice_carry_push(&c, frame, 320U, 256U), 2, "chunk=256 时一次 2 帧");

    /* chunk 非法不得崩、不得越界 */
    t_eq_int((long)voice_carry_push(&c, frame, 320U, 0U), 0, "chunk=0 返回 0");
    t_eq_int((long)voice_carry_push(&c, frame, 320U, APP_VOICE_CARRY_SAMPLES + 1U), 0,
             "chunk 超容量返回 0");
    t_eq_int((long)voice_carry_push(NULL, frame, 320U, 512U), 0, "空 carry 返回 0");

    /* 超容量 push：丢最老，保住最新，且不越界（ASan 会在这里抓） */
    voice_carry_reset(&c);
    static int16_t big[APP_VOICE_CARRY_SAMPLES + 500U];
    for (size_t i = 0; i < sizeof(big) / sizeof(big[0]); i++) {
        big[i] = seq_at(i);
    }
    const size_t ready = voice_carry_push(&c, big, sizeof(big) / sizeof(big[0]), 512U);
    t_eq_int((long)c.n, (long)APP_VOICE_CARRY_SAMPLES, "超容量后 carry 恰好装满");
    t_eq_int((long)ready, (long)(APP_VOICE_CARRY_SAMPLES / 512U), "装满后可喂 4 帧");
    t_eq_int((long)voice_carry_head(&c)[0],
             (long)seq_at((sizeof(big) / sizeof(big[0])) - APP_VOICE_CARRY_SAMPLES),
             "丢弃的是最老的样本，起点是保留段的第一个");

    /* consume 超过持有量：归零，不得下溢 */
    voice_carry_consume(&c, APP_VOICE_CARRY_SAMPLES * 4U);
    t_eq_int((long)c.n, 0, "consume 过量归零");
}

int main(void)
{
    test_downmix();
    test_rms();
    test_carry_steady();
    test_carry_edges();
    return t_summary();
}
