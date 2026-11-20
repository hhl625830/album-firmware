/**
 * app_err.h — 全局错误码（开发文档 §2.3）
 *
 * 负值域按域划分，新增错误码只能落在所属域的区段内，不得跨区段占用。
 * 全工程所有对外 API 只返回 app_err_t，禁止混用 esp_err_t（hal 层转换后向上抛）。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_OK = 0,

    /* ---------- -1 ~ -99 通用 ---------- */
    APP_ERR_INVALID_ARG   = -1,
    APP_ERR_NO_MEM        = -2,
    APP_ERR_TIMEOUT       = -3,
    APP_ERR_NOT_SUPPORTED = -4,
    APP_ERR_INVALID_STATE = -5,
    APP_ERR_BUSY          = -6,
    APP_ERR_PARSE         = -7, /* 报文/字段结构非法（不可重试，重试也一样） */
    APP_ERR_NOT_FOUND     = -8, /* 报文合法但不含所请求的键/元素 */

    /* ---------- -100 ~ -199 存储 ---------- */
    APP_ERR_MOUNT         = -100,
    APP_ERR_NO_SPACE      = -101,
    APP_ERR_HASH_MISMATCH = -102,
    APP_ERR_IO            = -103,
    APP_ERR_NOT_CACHED    = -104,

    /* ---------- -200 ~ -299 网络 ---------- */
    APP_ERR_WIFI          = -200,
    APP_ERR_HTTP          = -201,
    APP_ERR_AUTH          = -202,
    APP_ERR_OFFLINE       = -203,

    /* ---------- -300 ~ -399 音频 / 语音 ---------- */
    APP_ERR_I2S           = -300,
    APP_ERR_CODEC         = -301,
    APP_ERR_AFE           = -302,
    /* 语音识别侧失败（上行拿到 asr.status=empty / 上游 5xx / 超时）。
     * 与 APP_ERR_PARSE 分开：后者是「报文结构不对」（我方 bug，要 ERROR 日志），
     * 前者是「报文完全合法，只是没听清」（用户再说一次即可，不该计入服务可用性）。 */
    APP_ERR_ASR           = -303,
    /* 语音侧拿不到那块 320KiB 录音缓冲（app_buf_voice_rec() 返回 NULL）。
     * 注意与分配处的错误码分工：app_buf_init() 分配失败返回 APP_ERR_NO_MEM（设计 T01 口径），
     * 「池没就绪」这件事在**使用处**才翻译成 VOICE_BUF —— 一个描述原因，一个描述后果，
     * 日志里能直接分出是开机时没拿到内存，还是运行中越界/未初始化。
     * 这是语音入口的整域降级：其余功能照旧，屏上常驻「麦克风不可用」横条。 */
    APP_ERR_VOICE_BUF     = -304,

    /* ---------- -400 ~ -499 显示 / 图片 ---------- */
    APP_ERR_DECODE        = -400,
    APP_ERR_LVGL          = -401,

    /* ---------- -500 ~ -599 OTA ---------- */
    APP_ERR_OTA_VERIFY    = -500,
    APP_ERR_OTA_ROLLBACK  = -501,
} app_err_t;

#ifdef __cplusplus
}
#endif
