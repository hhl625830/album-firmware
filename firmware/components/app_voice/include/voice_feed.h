/**
 * voice_feed.h — AFE feed 失败决策器（纯逻辑，host 可测）
 *
 * 为什么要有这个模块（真机 bug 2026-11-20，见架构文档「实现期修订记录」第 4 条）：
 *   feed_audio() 原先是 `if (feed() != APP_OK) break;` —— feed 失败就跳出循环，
 *   连带把 fetch() 也跳过了。而 AFE 的 FEED ringbuffer **只能由 fetch() 排空**
 *   （esp-sr 报错原文 "Please use fetch() to read data to avoid data loss or
 *   overwriting"）。于是「一次偶发 feed -302 → break → 不 fetch → 环永久满 →
 *   feed 永久 -302」形成死锁，唤醒事件一次都不触发，而 carry 卡死在满值。
 *
 *   这个 bug 的 host 单测覆盖不到，因为死锁在 feed_audio 的**控制流**里，
 *   而过去只测了 voice_carry_push/consume 的数学。把控制流决策抽成这里的纯函数，
 *   feed 返回值可注入，host 就能模拟 [-302, -302, OK] 验证「失败不丢数据 + 能恢复」。
 *
 * 决策原则：
 *   - feed 成功 → consume 一份 carry → 继续（consume 后才有空间推进）
 *   - feed 失败 → **不 consume**（音频留在 carry，下一轮重试）
 *   - 连续失败达阈值 → reset AFE ringbuffer + 清 carry + 本帧止步（最后手段）
 *
 * 纯逻辑：不 include 任何 FreeRTOS / esp 头，只依赖 app_err_t。
 */
#pragma once

#include <stddef.h> /* size_t */
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 连续 feed 失败达到此次数即判 AFE 卡死，触发 afe_port_reset_buffer()。
 *
 * 这是"连续 N 帧"而非"累计 N 次"：任何一次 feed 成功都把 fail_streak 清零，
 * 所以 N 是**真正无中断的连续失败帧数**，不是一辈子攒出来的总数。
 *
 * N=8 的取值理由（两个约束夹逼）：
 *   - 下界要盖住 flash/cache 抖动最坏情况：OTA 擦一个扇区会关 cache 并停另一核
 *     最长约 50ms（技术方案 §4 与 app_voice.c 的 OTA 门禁注释），这期间 AFE 的
 *     DSP 取不到数据、feed 会被拒。（OTA 期间本就停喂 AFE，但擦写余波与显示刷图
 *     仍可能造成短时抖动。）
 *     每帧重试间隔 = vTaskDelay(1 tick=1ms) + 一次 fetch（实测 4ms、最坏 100ms
 *     超时），8 次 ≈ 40ms（fetch 正常）~800ms（全部超时）—— 正常路径下正好
 *     跨过 50ms 抖动窗口，抖动期内不会误 reset。
 *   - 上界不能让"说一句话就被 reset 掉"：一句话的录音期 1.2~10s，期间 feed 每
 *     20ms 成功一次、streak 持续被清零。只要 AFE 还在正常出帧，哪怕偶发一两次
 *     -302 也到不了 8 连续；真到 8 次全失败，说明确实卡死，此时 reset 是唯一出路。
 *
 * 落在 team-lead 给的 5~10 帧区间内偏中：太小误伤抖动，太大恢复太慢（用户对着
 * 没反应的相框多等）。真机若测得抖动更长可上调，但须同步此注释。
 */
#define VOICE_FEED_RESET_THRESHOLD 8U

/** feed 一次之后该做什么 */
typedef enum {
    VFD_CONSUME = 0, /**< feed 成功：consume 一份 carry，循环继续 */
    VFD_HOLD,        /**< feed 失败：不 consume、不减 ready，稍后重试同一份 */
    VFD_RESET_ABORT  /**< 连续失败达阈值：reset AFE + 清 carry + 退出本帧 */
} voice_feed_decision_t;

/** 决策器状态。全部是无符号计数，host 可直接断言。 */
typedef struct {
    uint32_t fail_streak;  /**< 当前连续失败数（feed 成功即清零） */
    uint32_t feed_total;   /**< 累计 feed 尝试次数（含失败，可观测） */
    uint32_t feed_fail;    /**< 累计 feed 失败次数 */
    uint32_t reset_count;  /**< 累计触发 reset 次数 */
} voice_feed_gate_t;

/** 清零决策器。开机或 AFE 重新初始化后调用。 */
void voice_feed_gate_init(voice_feed_gate_t *gate);

/**
 * 把 esp-sr `feed()` 的**原始返回值**翻译成 app_err_t。
 *
 * 【真正的根因，2026-11-20】esp_afe_sr_iface.h 的 feed 契约是
 * `@return The size of input` —— 成功返回**写入的样本/字节数（正数）**，
 * 失败返回 0 或负值。上一版 afe_port.c 写成
 * `(feed() == 0) ? APP_OK : APP_ERR_AFE`，判反了：真机 chunk=160 时
 * 成功返回 160 被判成 APP_ERR_AFE(-302)，于是每一次 feed 都被当失败。
 *
 * 判定严格只看 `raw > 0`：官方只说 "size of input"，单位可能是 samples
 * (=chunk) 或 bytes(=chunk×2)，**绝不硬编码 ==chunk / ==160** —— 否则 esp-sr
 * 一旦按 bytes 返回（=320），==160 又会把成功误判成失败，重蹈覆辙。
 *
 * chunk 保留在签名里，是给调用方日志对照「期望写入量」、以及将来确认单位后
 * 加合法性校验的锚点；判定本身不依赖它，以免把「单位未定」固化进逻辑。
 * 本函数放纯逻辑模块（而非 afe_port.c）就是为了让 host 能注入 raw 验证协议。
 *
 * @param raw    feed() 的原始返回值
 * @param chunk  本配置的喂帧样本数（afe_port_chunk_samples()），可传 0
 * @return       raw>0 → APP_OK；否则 → APP_ERR_AFE
 */
app_err_t afe_feed_ret_to_err(int raw, size_t chunk);

/**
 * 根据一次 feed 的返回值给出决策，并更新统计。
 *
 * @param gate      决策器状态，不可为 NULL
 * @param feed_ret  afe_port_feed() 的返回值（恶意/异常值按失败处理）
 * @return          本次该执行的动作
 */
voice_feed_decision_t voice_feed_on_attempt(voice_feed_gate_t *gate, app_err_t feed_ret);

#ifdef __cplusplus
}
#endif
