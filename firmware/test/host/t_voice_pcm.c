/**
 * t_voice_pcm.c — 降混（采集层）、AEC 交织、carry 累加器（语音层）的 host 单测
 *
 * 一个用例文件覆盖相邻的两段流水线：
 *   采集 2×320 → audio_pcm_downmix() → M 单声道 320
 *   R 参考 320 → voice_aec_interleave() → M/R 交织 640 → voice_carry_push() → AFE chunk
 * 分开写会各自漏掉「接缝处」的问题（交织顺序反了 / carry 按错误的帧长重排）。
 *
 * 【AEC 回采，2026-12-16】AFE 输入改成 "MR"，carry 现在按 2×chunk 个交织样本喂帧，
 * 所以本文件的守恒测试全部改成逐交织样本对账 —— 只测单声道会漏掉「R 错位一路」这种
 * 在外面表现为「播报时还是会被自己唤醒」的 bug。
 *
 * 【chunk 参数化】守恒测试必须对任意合法 chunk 都成立：真机 AEC 开后 chunk=512，
 * 关 AEC 时是 160；两者都要跑，守恒律若只在某个 chunk 下成立就是 bug。
 */
#include "t.h"

#include "app_audio.h"
#include "voice_pcm.h"

/** 真机 AEC 开启后的每通道喂帧长度（16k × 32ms） */
#define AFE_CHUNK_AEC 512U
/** 关 AEC 时的历史喂帧长度（16k × 10ms），留住防回归 */
#define AFE_CHUNK_PLAIN 160U

/** 造一个可复算的序列：既能查「值对不对」，也能查「数量对不对」 */
static int16_t seq_at(size_t idx)
{
    return (int16_t)((int)((idx * 37U) % 20000U) - 10000);
}

static void test_downmix(void)
{
    t_begin("audio_pcm / 降混");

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
    t_eq_int(outa[3], -32768, "avg 双负峰不溢出");

    int16_t outi[2] = { 0 };
    audio_pcm_downmix(in, 2, 99U, outi);
    t_eq_int(outi[0], 100, "非法枚举退化为 slot0");
    t_eq_int(outi[1], 200, "非法枚举第 2 帧");

    const int16_t in2[4] = { 1000, 0, 0, 1000 };
    int16_t out2[2] = { 0 };
    audio_pcm_downmix(in2, 2, APP_AUDIO_MONO_AVG, out2);
    t_eq_int(out2[0], 500, "avg 一路静音时取半幅");
    t_eq_int(out2[1], 500, "avg 另一路静音时同样半幅");

    int16_t inplace[8] = { 1, 101, 2, 102, 3, 103, 4, 104 };
    audio_pcm_downmix(inplace, 4, APP_AUDIO_MONO_SLOT1, inplace);
    t_eq_int(inplace[0], 101, "就地降混第 1 个");
    t_eq_int(inplace[1], 102, "就地降混第 2 个");
    t_eq_int(inplace[2], 103, "就地降混第 3 个");
    t_eq_int(inplace[3], 104, "就地降混第 4 个");

    t_true(APP_AUDIO_MONO_SLOT == APP_AUDIO_MONO_SLOT0 || APP_AUDIO_MONO_SLOT == APP_AUDIO_MONO_SLOT1 ||
               APP_AUDIO_MONO_SLOT == APP_AUDIO_MONO_AVG,
           "APP_AUDIO_MONO_SLOT 取值合法");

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

static void test_aec_interleave(void)
{
    t_begin("voice_aec / M-R 交织");

    const int16_t mic[4] = { 1, 2, 3, 4 };
    const int16_t ref[4] = { 11, 12, 13, 14 };
    int16_t out[8] = { 0 };
    voice_aec_interleave(mic, ref, 4U, out);

    t_eq_int(out[0], 1, "第 1 帧 M");
    t_eq_int(out[1], 11, "第 1 帧 R（紧跟 M，不是放在整段末尾）");
    t_eq_int(out[2], 2, "第 2 帧 M");
    t_eq_int(out[3], 12, "第 2 帧 R");
    t_eq_int(out[6], 4, "末帧 M");
    t_eq_int(out[7], 14, "末帧 R");

    /* 无播放时参考必须逐帧给零，而不是停喂 —— AEC 时间基不能断 */
    const int16_t zero[4] = { 0, 0, 0, 0 };
    int16_t silent[8] = { 0 };
    voice_aec_interleave(mic, zero, 4U, silent);
    t_eq_int(silent[0], 1, "无播放 M 仍进");
    t_eq_int(silent[1], 0, "无播放 R 为全零");
    t_eq_int(silent[7], 0, "无播放末帧 R 仍占位");

    /* 空指针安全（ASan 抓越界） */
    voice_aec_interleave(NULL, ref, 4U, out);
    voice_aec_interleave(mic, NULL, 4U, out);
    voice_aec_interleave(mic, ref, 4U, NULL);
    t_true(1, "空指针不崩");
}

/**
 * carry 稳态守恒，对给定 chunk 参数化。
 * chunk 是每通道样本数；carry.n 记的是交织样本数（2×）。
 */
static void test_carry_steady_for_chunk(size_t chunk)
{
    char name[96];
    snprintf(name, sizeof(name), "carry 稳态 chunk=%u(MR)", (unsigned)chunk);
    t_begin(name);

    voice_carry_t c;
    voice_carry_reset(&c);
    t_eq_int((long)c.n, 0, "reset 后无残留");

    int16_t frame[APP_AUDIO_MONO_SAMPLES * 2U];
    size_t produced = 0U;
    size_t bad      = 0U;
    size_t pushes_with_2 = 0U;

    for (size_t f = 0U; f < 1000U; f++) {
        for (size_t i = 0U; i < APP_AUDIO_MONO_SAMPLES * 2U; i++) {
            frame[i] = seq_at(f * APP_AUDIO_MONO_SAMPLES * 2U + i);
        }
        const size_t ready = voice_carry_push(&c, frame, APP_AUDIO_MONO_SAMPLES, chunk);
        if (ready >= 2U) {
            pushes_with_2++;
        }
        for (size_t r = 0U; r < ready; r++) {
            const int16_t *head = voice_carry_head(&c);
            for (size_t j = 0U; j < chunk * 2U; j++) {
                if (head[j] != seq_at(produced + j)) {
                    bad++;
                }
            }
            produced += chunk * 2U;
            voice_carry_consume(&c, chunk);
        }
    }

    char buf[128];
    snprintf(buf, sizeof(buf), "序列守恒：喂出去的 %u 帧逐样本等于输入交织序列",
             (unsigned)(1000U * APP_AUDIO_MONO_SAMPLES / chunk));
    t_eq_int((long)bad, 0, buf);
    t_eq_int((long)produced, 1000L * APP_AUDIO_MONO_SAMPLES * 2L,
             "样本守恒：1000×320 帧的 M/R 全部喂出，零丢零重");
    snprintf(buf, sizeof(buf), "结束时无残留（1000×320 %% %u = 0）", (unsigned)chunk);
    t_eq_int((long)c.n, 0, buf);

    if (chunk > APP_AUDIO_MONO_SAMPLES) {
        t_eq_int((long)pushes_with_2, 0, "chunk>320：稳态每次最多攒够 1 帧");
    } else {
        t_true(pushes_with_2 > 0U, "chunk≤320：每次 push 会一次吐出 ≥2 帧");
    }
}

static void test_carry_steady(void)
{
    test_carry_steady_for_chunk(AFE_CHUNK_AEC);
    test_carry_steady_for_chunk(AFE_CHUNK_PLAIN);
}

static void test_carry_edges(void)
{
    t_begin("voice_pcm / carry 边界（MR）");

    voice_carry_t c;
    voice_carry_reset(&c);

    int16_t frame[APP_AUDIO_MONO_SAMPLES * 2U];
    for (size_t i = 0U; i < APP_AUDIO_MONO_SAMPLES * 2U; i++) {
        frame[i] = seq_at(i);
    }

    t_eq_int((long)voice_carry_push(&c, frame, APP_AUDIO_MONO_SAMPLES, AFE_CHUNK_AEC), 0,
             "320 < 512 不喂");
    t_eq_int((long)c.n, 640, "carry 记 640 个交织样本");
    t_eq_int((long)voice_carry_push(&c, frame, APP_AUDIO_MONO_SAMPLES, AFE_CHUNK_AEC), 1,
             "再 320 → 凑够 1 帧");
    t_eq_int((long)c.n, 1280, "push 后记 1280");
    voice_carry_consume(&c, AFE_CHUNK_AEC);
    t_eq_int((long)c.n, 256, "consume 512/通道后剩 256 交织样本");

    voice_carry_reset(&c);
    t_eq_int((long)voice_carry_push(&c, frame, APP_AUDIO_MONO_SAMPLES, AFE_CHUNK_PLAIN), 2,
             "chunk=160：一帧 push 320 → 吐 2 帧");
    t_eq_int((long)c.n, 640, "push 只入栈不消费");
    voice_carry_consume(&c, AFE_CHUNK_PLAIN);
    voice_carry_consume(&c, AFE_CHUNK_PLAIN);
    t_eq_int((long)c.n, 0, "吐 2 帧后无残留");

    voice_carry_reset(&c);
    (void)voice_carry_push(&c, frame, APP_AUDIO_MONO_SAMPLES, 256U);
    t_eq_int((long)voice_carry_push(&c, frame, APP_AUDIO_MONO_SAMPLES, 256U), 2,
             "chunk=256 时一次 2 帧");

    t_eq_int((long)voice_carry_push(&c, frame, APP_AUDIO_MONO_SAMPLES, 0U), 0, "chunk=0 返回 0");
    t_eq_int((long)voice_carry_push(&c, frame, APP_AUDIO_MONO_SAMPLES,
                                    APP_VOICE_CARRY_SAMPLES + 1U), 0,
             "chunk 超容量返回 0");
    t_eq_int((long)voice_carry_push(NULL, frame, APP_AUDIO_MONO_SAMPLES, AFE_CHUNK_AEC), 0,
             "空 carry 返回 0");

    /* 超容量 push：丢最老的交织样本（M/R 成对），不越界 */
    voice_carry_reset(&c);
    static int16_t big[APP_VOICE_CARRY_SAMPLES * 2U + 500U];
    for (size_t i = 0U; i < sizeof(big) / sizeof(big[0]); i++) {
        big[i] = seq_at(i);
    }
    const size_t total = sizeof(big) / sizeof(big[0]);
    const size_t ready = voice_carry_push(&c, big, total / 2U, AFE_CHUNK_AEC);
    t_eq_int((long)c.n, (long)(APP_VOICE_CARRY_SAMPLES * 2U), "超容量后 carry 恰好装满");
    t_eq_int((long)ready, (long)(APP_VOICE_CARRY_SAMPLES / AFE_CHUNK_AEC), "装满后可喂 4 帧");
    t_eq_int((long)voice_carry_head(&c)[0], (long)seq_at(total - APP_VOICE_CARRY_SAMPLES * 2U),
             "丢弃的是最老的交织样本，起点是保留段的第一个");

    /* chunk 是每通道口径：2048/通道 = 4096 交织样本，正好把 carry 吃空 */
    voice_carry_consume(&c, APP_VOICE_CARRY_SAMPLES);
    t_eq_int((long)c.n, 0, "consume 过量归零");
}

int main(void)
{
    test_downmix();
    test_rms();
    test_aec_interleave();
    test_carry_steady();
    test_carry_edges();
    return t_summary();
}
