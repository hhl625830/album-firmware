/**
 * audio_pcm.c — 采集帧降混（纯逻辑：只依赖 libc + app_audio.h）
 *
 * 为什么这段逻辑住在 app_audio 而不是 app_voice：
 * 「2 路交织里取哪一路」是**采集格式怎么用**的问题，不是语音的问题。放在采集层的好处是
 * 只有一份实现 —— voice 热路径、控制台 `mic level`、将来任何读单声道的消费者，
 * 走的都是同一个函数，不会出现「控制台测的那份数据」和「录音用的那份数据」不是同一份。
 *
 * 为什么单独一个 .c：app_audio.c 里全是 esp_codec_dev / I2S 的调用，host 编译不了；
 * 而这段取舍逻辑恰恰是**最需要穷举测试**的部分（两路平均会不会相消、负峰相加会不会
 * 溢出）。把它拆成不含任何 esp 头的翻译单元，`cc + ASan` 就能直接跑（t_voice_pcm）。
 */
#include "app_audio.h"

void audio_pcm_downmix(const int16_t *interleaved2ch, size_t frames, uint8_t mode, int16_t *mono)
{
    if (interleaved2ch == NULL || mono == NULL || frames == 0U) {
        return;
    }

    /* 就地降混是安全的：输出下标 i 恒 ≤ 输入下标 2i，第 i 次写入踩到的位置只可能被
     * 第 j = i/2 次读取用过，而那次已经发生过了。留这条注释是因为「看起来像自我覆盖」
     * 的代码下一次重构最容易被顺手改成两块缓冲（于是热路径多 640B 拷贝）。 */
    switch (mode) {
        case APP_AUDIO_MONO_SLOT1:
            for (size_t i = 0; i < frames; i++) {
                mono[i] = interleaved2ch[2U * i + 1U];
            }
            break;
        case APP_AUDIO_MONO_AVG:
            for (size_t i = 0; i < frames; i++) {
                /* 先升到 int32 再平均：两个 -32768 相加在 int16 里会溢出成 0 */
                const int32_t a = interleaved2ch[2U * i];
                const int32_t b = interleaved2ch[2U * i + 1U];
                mono[i] = (int16_t)((a + b) / 2);
            }
            break;
        case APP_AUDIO_MONO_SLOT0:
        default:
            /* 非法值也走这条：宁可唤醒率差点，也不能因为宏写错就读越界 */
            for (size_t i = 0; i < frames; i++) {
                mono[i] = interleaved2ch[2U * i];
            }
            break;
    }
}

void audio_pcm_mono_to_stereo(const int16_t *mono, size_t frames, int16_t *interleaved2ch)
{
    if (mono == NULL || interleaved2ch == NULL || frames == 0U) {
        return;
    }
    /* 两个 slot 都给同一个样本：板级只有一路功放/一个喇叭，双声道槽位是 I2S 格式要求，
     * 不是立体声。留注释是防止以后有人「顺手做个声道分离」——那会让 mono 输入只在一侧响。 */
    for (size_t i = 0; i < frames; i++) {
        const int16_t s = mono[i];
        interleaved2ch[2U * i]       = s;
        interleaved2ch[2U * i + 1U]  = s;
    }
}

size_t audio_pcm_pack_frame_2ch(const int16_t *mono, size_t avail_samples, size_t frame_samples,
                                int16_t *out_interleaved2ch)
{
    if (out_interleaved2ch == NULL || frame_samples == 0U) {
        return 0U;
    }

    size_t n = 0U;
    if (mono != NULL && avail_samples > 0U) {
        n = (avail_samples < frame_samples) ? avail_samples : frame_samples;
        for (size_t i = 0; i < n; i++) {
            const int16_t s = mono[i];
            out_interleaved2ch[2U * i]      = s;
            out_interleaved2ch[2U * i + 1U] = s;
        }
    }
    /* 尾帧补零：s_tx_buf 是静态复用的，不补零会把上一帧的尾巴当成这一帧播出去 */
    for (size_t k = 2U * n; k < 2U * frame_samples; k++) {
        out_interleaved2ch[k] = 0;
    }
    return n;
}
