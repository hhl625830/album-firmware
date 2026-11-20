/**
 * t_voice_rec.c — 录音缓冲与 WAV 就地打包的 host 单测
 *
 * 为什么 WAV 头要逐字节断言：后端 `voice-audio.ts::parseWav()` 是按字段严格校验的
 * （采样率必须 16000、位深必须 16、声道必须 1、duration 必须在 200~10500ms）。
 * 头里任何一个字节写错，后端就返回 400 INVALID_AUDIO —— 而设备侧看到的是
 * 「没听清」，两边日志对不上，只能靠抓包。这里 44 字节全对一遍，成本 1 分钟。
 *
 * 另外两条边界是防踩内存的：缓冲是 PSRAM 里的静态池，越界写会踩到隔壁的图片解码
 * ——是"偶发花屏"级别的故障，ASan 在这里能当场抓住。
 */
#include "t.h"

#include "app_buf.h"
#include "voice_rec.h"

/** 320KiB 静态池（与真机同一尺寸，越界会在 ASan 下立刻报） */
static uint8_t g_buf[APP_BUF_VOICE_REC_BYTES];

/** pcm_bytes = 640（20ms）时的完整期望头：所有数字手算，不从实现里抄 */
static const uint8_t k_head_640[44] = {
    'R',  'I',  'F',  'F',  0xA4, 0x02, 0x00, 0x00, /* RIFF size = 36+640 = 676 = 0x02A4 */
    'W',  'A',  'V',  'E',  'f',  'm',  't',  ' ',  /* WAVE fmt  */
    16,   0x00, 0x00, 0x00,                          /* fmt chunk size = 16 */
    0x01, 0x00,                                      /* PCM = 1 */
    0x01, 0x00,                                      /* channels = 1 */
    0x80, 0x3E, 0x00, 0x00,                          /* 16000 = 0x3E80 */
    0x00, 0x7D, 0x00, 0x00,                          /* 32000 = 0x7D00 byte rate */
    0x02, 0x00,                                      /* block align = 2 */
    0x10, 0x00,                                      /* bits = 16 */
    'd',  'a',  't',  'a',  0x80, 0x02, 0x00, 0x00,  /* data size = 640 = 0x0280 */
};

static void test_begin_and_header(void)
{
    t_begin("voice_rec / 头与整包长度");

    voice_rec_t r;
    t_eq_int((long)voice_rec_begin(&r, g_buf, APP_BUF_VOICE_REC_BYTES), APP_OK, "begin 成功");
    t_eq_int((long)r.pcm_bytes, 0, "初始 0 字节");
    t_eq_int((long)voice_rec_finish(&r), 0, "空录音 finish 返回 0（调用方据此发 ERR_ASR）");
    t_eq_int((long)voice_rec_duration_ms(&r), 0, "空录音时长 0");

    /* 320 样本 = 640B = 20ms */
    int16_t pcm[320];
    for (size_t i = 0; i < 320U; i++) {
        pcm[i] = (int16_t)(i * 100);
    }
    t_eq_int((long)voice_rec_append(&r, pcm, 320U), APP_OK, "追加 20ms");
    t_eq_int((long)r.pcm_bytes, 640, "已写 640B");
    t_eq_int((long)voice_rec_duration_ms(&r), 20, "时长 20ms");

    const size_t total = voice_rec_finish(&r);
    t_eq_int((long)total, 44 + 640, "整包 = 44 + 640");

    int bad = 0;
    for (size_t i = 0; i < 44U; i++) {
        if (g_buf[i] != k_head_640[i]) {
            bad++;
            char buf[128];
            snprintf(buf, sizeof(buf), "byte[%u] got=0x%02X want=0x%02X", (unsigned)i,
                     (unsigned)g_buf[i], (unsigned)k_head_640[i]);
            t_ok(0, "WAV 头逐字节", buf);
        }
    }
    t_eq_int(bad, 0, "44 字节头全部相符");

    /* 头写完之后 PCM 必须原封不动（就地覆盖只碰前 44 字节） */
    int pcm_bad = 0;
    for (size_t i = 0; i < 320U; i++) {
        const int16_t got = (int16_t)((uint16_t)g_buf[44 + 2 * i] |
                                      ((uint16_t)g_buf[44 + 2 * i + 1] << 8));
        if (got != pcm[i]) {
            pcm_bad++;
        }
    }
    t_eq_int(pcm_bad, 0, "PCM 区未被头覆盖");
}

static void test_full_10s(void)
{
    t_begin("voice_rec / 10s 上限");

    voice_rec_t r;
    (void)voice_rec_begin(&r, g_buf, APP_BUF_VOICE_REC_BYTES);

    static int16_t block[512]; /* 32ms 一块，与 AFE 输出同长 */
    memset(block, 0x11, sizeof(block));

    /* 喂满 10s：10000/32 = 312.5 → 313 块 = 320256B，超过 320000 就应被拒 */
    size_t accepted = 0U;
    size_t rejected = 0U;
    for (int i = 0; i < 400; i++) {
        if (voice_rec_append(&r, block, 512U) == APP_OK) {
            accepted++;
        } else {
            rejected++;
        }
    }
    t_eq_int((long)accepted, 312, "接受 312 块（319488B ≤ 320000B）");
    t_true(rejected > 0, "第 313 块起被拒绝");
    t_true(r.overflow, "拒绝时置 overflow");
    t_true(r.pcm_bytes <= (size_t)APP_VOICE_REC_PCM_MAX_BYTES, "PCM 不越过 10s 上限");

    const size_t total = voice_rec_finish(&r);
    t_eq_int((long)total, 44L + (long)r.pcm_bytes, "整包 = 头 + PCM");
    /* RIFF size 字段 = total - 8，逐字节核对高两个字节 */
    const uint32_t riff = (uint32_t)(total - 8U);
    t_eq_int(g_buf[4], (uint8_t)(riff & 0xFFU), "RIFF size[0]");
    t_eq_int(g_buf[5], (uint8_t)((riff >> 8) & 0xFFU), "RIFF size[1]");
    t_eq_int(g_buf[6], (uint8_t)((riff >> 16) & 0xFFU), "RIFF size[2]");
    t_eq_int(g_buf[7], (uint8_t)((riff >> 24) & 0xFFU), "RIFF size[3]");
}

static void test_preroll(void)
{
    t_begin("voice_rec / 预录");

    voice_rec_t r;
    (void)voice_rec_begin(&r, g_buf, APP_BUF_VOICE_REC_BYTES);

    int16_t pre[APP_VOICE_PREROLL_SAMPLES];
    for (size_t i = 0; i < (size_t)APP_VOICE_PREROLL_SAMPLES; i++) {
        pre[i] = (int16_t)(i % 2000);
    }

    t_eq_int((long)voice_rec_seed_preroll(&r, pre, (size_t)APP_VOICE_PREROLL_SAMPLES), APP_OK,
             "整段预录写入");
    t_eq_int((long)r.pcm_bytes, (long)((size_t)APP_VOICE_PREROLL_SAMPLES * 2U), "4800 样本 = 9600B");
    t_eq_int((long)r.preroll_n, (long)APP_VOICE_PREROLL_SAMPLES, "preroll_n 记账");
    t_eq_int((long)voice_rec_duration_ms(&r), 300, "预录 300ms");
    t_eq_int((long)r.buf[44], (uint8_t)(0 & 0xFF), "PCM 从第 44 字节开始（低字节）");
    t_eq_int((long)r.buf[45], 0, "PCM 从第 44 字节开始（高字节）");

    /* 超长预录：只留最新的 300ms */
    (void)voice_rec_begin(&r, g_buf, APP_BUF_VOICE_REC_BYTES);
    static int16_t longpre[APP_VOICE_PREROLL_SAMPLES + 1200U];
    for (size_t i = 0; i < sizeof(longpre) / sizeof(longpre[0]); i++) {
        longpre[i] = (int16_t)(i % 3000);
    }
    t_eq_int((long)voice_rec_seed_preroll(&r, longpre, sizeof(longpre) / sizeof(longpre[0])), APP_OK,
             "超长预录被接受");
    t_eq_int((long)r.pcm_bytes, (long)((size_t)APP_VOICE_PREROLL_SAMPLES * 2U), "仍只留 4800 样本");
    const int16_t first =
        (int16_t)((uint16_t)g_buf[44] | ((uint16_t)g_buf[45] << 8));
    t_eq_int(first, (long)(((sizeof(longpre) / sizeof(longpre[0])) - APP_VOICE_PREROLL_SAMPLES) % 3000),
             "保留的是最新的 300ms（最老被丢）");

    /* 0 样本预录不是错误（唤醒词正好在句首） */
    (void)voice_rec_begin(&r, g_buf, APP_BUF_VOICE_REC_BYTES);
    t_eq_int((long)voice_rec_seed_preroll(&r, NULL, 0), APP_OK, "空预录 OK");
    t_eq_int((long)r.pcm_bytes, 0, "空预录不写字节");
}

static void test_reject(void)
{
    t_begin("voice_rec / 参数与越界");

    voice_rec_t r;
    t_eq_int((long)voice_rec_begin(&r, NULL, 1024), APP_ERR_INVALID_ARG, "buf=NULL 拒绝");
    t_eq_int((long)voice_rec_begin(&r, g_buf, 44), APP_ERR_INVALID_ARG, "cap=44 拒绝（放不下 PCM）");
    t_eq_int((long)voice_rec_begin(&r, g_buf, 0), APP_ERR_INVALID_ARG, "cap=0 拒绝");
    t_eq_int((long)voice_rec_begin(NULL, g_buf, 1024), APP_ERR_INVALID_ARG, "r=NULL 拒绝");

    t_eq_int((long)voice_rec_append(&r, NULL, 10), APP_ERR_INVALID_STATE, "未 begin 时 append 拒绝");
    t_eq_int((long)voice_rec_finish(&r), 0, "未 begin 时 finish 返回 0");
    t_eq_int((long)voice_rec_seed_preroll(&r, NULL, 0), APP_ERR_INVALID_STATE, "未 begin 时 seed 拒绝");

    (void)voice_rec_begin(&r, g_buf, APP_BUF_VOICE_REC_BYTES);
    int16_t one = 1;
    t_eq_int((long)voice_rec_append(&r, NULL, 1), APP_ERR_INVALID_ARG, "pcm=NULL 拒绝");
    t_eq_int((long)voice_rec_append(&r, &one, 0), APP_ERR_INVALID_ARG, "samples=0 拒绝");
    t_eq_int((long)r.pcm_bytes, 0, "被拒的调用不写字节");
}

int main(void)
{
    test_begin_and_header();
    test_full_10s();
    test_preroll();
    test_reject();
    return t_summary();
}
