/**
 * ble_frag.h — BLE 凭据分片的纯逻辑（v1 兼容 + v2 序号/重传）
 *
 * 为什么单独成模块：分片拼错是「手机显示已发送、相框密码却是半截」的根因，
 * 而 NimBLE 回调没法在 host 上跑。把判据抽成只依赖 libc 的纯函数，才能穷举
 * 丢片 / 重片 / 乱序 / 半片残留这些现场极难复现的错法。
 *
 * 两条协议共存（首字节区分）：
 *
 *   v1（老小程序，无序号）：[总长 u8][body...]  首片 16B = 1 + 15，后续 15B
 *   v2（本版）：            [0xA5][seq u8][total u8][body 片 ≤15B]
 *
 * v2 的 total 与 v1 的「总长」语义相同，都是 body（SSID\0PSK 或 id\0secret）
 * 的字节数，不含头。收齐后调用方从 f->buf 读 f->total 字节，与 v1 完全同构。
 *
 * ACK 帧走 STATUS 特征（3 字节）：[0xA5][seq][code]，由 ble_frag_feed 的
 * ack_seq / ack_code 输出，app_ble.c 负责 notify。v1 不产生 ACK。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** v2 分片/ACK 帧首字节。v1 首字节是 body 长度（1..95），永不取 0xA5。 */
#define BLE_FRAG_MAGIC 0xA5u
/** 每片 body 负载上限。3 字节头 + 15 = 18B，远离 iOS 微信的 20B 临界。 */
#define BLE_FRAG_PAYLOAD_MAX 15u
/** 缓冲上限。CRED_CAP / BIND_CAP 都小于它。 */
#define BLE_FRAG_BUF_MAX 128u

/** ACK code（STATUS 第三字节） */
typedef enum {
    BLE_FRAG_ACK_OK = 0,            /* 该 seq 已写入缓冲 */
    BLE_FRAG_ACK_DUP = 1,           /* seq 已收过，幂等确认，不重复写 */
    BLE_FRAG_ACK_OUT_OF_ORDER = 2,  /* seq 不对；ack_seq 带回期望的 seq */
    BLE_FRAG_ACK_BAD_TOTAL = 3      /* total 非法，手机应重开会话 */
} ble_frag_ack_t;

typedef enum {
    BLE_FRAG_NEED_MORE = 0,
    BLE_FRAG_COMPLETE,
    BLE_FRAG_DUP,
    BLE_FRAG_OUT_OF_ORDER,
    BLE_FRAG_BAD
} ble_frag_rc_t;

typedef struct {
    uint8_t  buf[BLE_FRAG_BUF_MAX];
    uint16_t total;     /* body 总长；0 = 会话未开始 */
    uint16_t have;      /* 已拼字节数 */
    uint8_t  next_seq;  /* v2 期望的下一片序号 */
    bool     v2;        /* 本次会话是 v2 */
} ble_frag_t;

/** 开新会话（连接建立、收齐、判定失败、断链时都要调用）。 */
void ble_frag_reset(ble_frag_t *f);

/**
 * 喂一片。返回 NEED_MORE / COMPLETE / DUP / OUT_OF_ORDER / BAD。
 *
 * @param cap       调用方缓冲容量（CRED_CAP / BIND_CAP）；total 必须 < cap，
 *                  留一字节给调用方补 NUL。
 * @param ack_seq   v2 时输出 ACK 帧的 seq（OUT_OF_ORDER 时为期望 seq）。
 * @param ack_code  v2 时输出 BLE_FRAG_ACK_*；v1 时 *ack_code = 0xFF（无 ACK）。
 *
 * COMPLETE 时 body 在 f->buf[0..f->total-1]，调用方负责后续解析与 reset。
 */
ble_frag_rc_t ble_frag_feed(ble_frag_t *f, const uint8_t *p, uint16_t n,
                            uint16_t cap, uint8_t *ack_seq, uint8_t *ack_code);

#ifdef __cplusplus
}
#endif
