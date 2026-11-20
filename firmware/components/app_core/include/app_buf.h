/**
 * app_buf.h — 大块静态缓冲池（语音录音 320KiB）
 *
 * 为什么需要它：录音要一块 10s × 16kHz × 16bit = 320000B 的连续缓冲，且**必须在
 * 语音任务里零分配零释放** —— 实时域禁止运行期堆操作是硬约束（infra/ci/check_fw_rt.sh
 * 第 2 条会直接拒绝 `malloc()`），而 PSRAM 的 heap_caps_malloc 在一次 10s 录音高峰
 * 撞上图片解码时本来就可能失败；失败点若在「用户刚说完话」那一刻，用户看到的是
 * 「说了没反应」。所以：**开机分配一次，之后只借指针**。
 *
 * 归属：app_core。理由是 app_buf 是 voice（写）与上行（读）之间唯一的公共祖先，
 * 放在 app_voice 里就等于让 app_net 反向依赖实时域。
 *
 * 与 app_ref 的分工（别混）：
 *   - app_ref：4 槽 × 8KB，**可变归属**的小载荷（ASR 文本 / 检索结果），带引用计数；
 *   - app_buf：1 块 320KiB，**单一归属**的大缓冲（录音），整个进程生命周期不迁移。
 * 录音不进 app_ref 是因为 320KiB × 引用计数没有第二个持有者，纯粹浪费。
 *
 * 本模块**不碰缓冲里的字节**：不做 memcpy、不写 WAV 头、不记账分片。
 * 那些都是 voice_rec_t（纯逻辑，host 可测）的事。这里只回答两个问题：
 * 「缓冲在哪」「这轮写了多少字节」。把拷贝也放进来，热路径上就会多一层不可测的间接。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 录音缓冲容量 = 10s × 16000 × 2B = 320000B，向上取整到 320KiB。
 *
 * 为什么不留 44B 给 WAV 头：头是**就地**覆盖写在前 44 字节（见 §2.10b），
 * 那 44B 属于 PCM 首帧的空间，超出部分由「10s 上限」在状态机里截断，
 * 所以净容量 320000B 仍然是 10.0s。多留 2768B 是为了让「凑满一帧 1024B」
 * 的尾部对齐不必做边界特判。
 */
#define APP_BUF_VOICE_REC_BYTES (320U * 1024U)

/**
 * 一次性把池子取好。由 app_core_init() 调用，**只有它可以调**。
 *
 * 幂等：重复调用直接返回首次结果（不重复分配）。
 * 失败返回 APP_ERR_NO_MEM（T01 设计口径），并打印 PSRAM / 内部堆余量 ——
 * 不阻断启动：相框没有麦克风仍然是个相框，而「因为录音缓冲没拿到就不开机」
 * 会让一个可用的设备变砖。
 *
 * 失败后 app_buf_voice_rec() 恒返回 NULL，语音侧据此向上抛 APP_ERR_VOICE_BUF
 * （区分「分配失败」与「用户没说话」这两种完全不同的失败，日志里要能分开统计）。
 */
app_err_t app_buf_init(void);

/**
 * 取录音缓冲指针。**返回值在进程生命周期内恒定**，调用方可以缓存它，
 * 但正确做法是每轮开始取一次（成本是一次空判，换来「池未就绪」的显式失败）。
 *
 * `out_cap` 可为 NULL。池未就绪时返回 NULL 且 *out_cap = 0。
 */
uint8_t *app_buf_voice_rec(size_t *out_cap);

/**
 * 归零写偏移。每轮录音开始时调一次（voice_rec_begin 之前）。
 *
 * 只改「本轮写了多少」这个计数，**不清缓冲内容**：320KiB memset 在 prio19 上
 * 要花 1~2ms，而新一帧一定会覆盖旧数据；清零唯一的好处是让「少写了一帧」这类
 * bug 看起来不像 bug。
 */
void app_buf_voice_rec_reset(void);

/**
 * 记录本轮实际写入的字节数。超出容量返回 APP_ERR_INVALID_ARG 且不改变记录值。
 *
 * 为什么要上层显式 commit 而不是在本模块里跟着 memcpy 自增：写入动作归 voice_rec_t
 * （纯逻辑），本模块只做一次交叉校验 —— 上行前 app_voice 会断言
 * 「WAV 总长 == used + 44」，长度对不上就是状态机有 bug，这种错在真机上只能靠
 * 日志对账发现，所以留这个入口。
 */
app_err_t app_buf_voice_rec_commit(size_t used);

/** 本轮已提交的字节数；未 commit 时为 0 */
size_t app_buf_voice_rec_used(void);

/** 池是否就绪（初始化成功）。给遥测与自检用，正常路径用指针判空即可 */
bool app_buf_ready(void);

#ifdef __cplusplus
}
#endif
