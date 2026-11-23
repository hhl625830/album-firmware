/**
 * t_voice_feed.c — feed 失败决策器 + feed() 返回值映射的 host 单测
 *
 * 【为什么这个文件被重写过一次，2026-11-20】
 * 真机 FEED 环死锁查到最后，根因不是控制流，而是 afe_port.c 把 esp-sr feed()
 * 的返回值判反了：官方契约 `@return The size of input`（成功返回写入的**正数**），
 * 旧代码写成 `(feed() == 0) ? APP_OK : APP_ERR_AFE`，于是真机返回 160 被判成 -302。
 *
 * 而 host 当时全绿仍漏掉，正因为本文件过去直接注入 `APP_OK`(=0) 当"feed 成功"、
 * `APP_ERR_AFE` 当"feed 失败" —— **把"0=成功"这个假协议固化进了测试**，还配了句
 * "-302 是环满被拒"的错误注释。纯逻辑测得再全，测的也是一份不存在的协议。
 *
 * 教训（已写进架构文档修订记录第 5 条）：封装第三方 API 时，返回值语义必须对着
 * 头文件逐字核对，且测试要从**原始返回值**出发经映射函数再进业务逻辑，不能在
 * 业务层凭空注入翻译后的正确值 —— 否则错误契约会被"全绿"保护起来。
 *
 * 现在：注入一律是 feed() 的 raw 整数，经 afe_feed_ret_to_err() 翻译后喂给决策器。
 */
#include "t.h"

#include "app_err.h"
#include "voice_feed.h"

/** 真机 chunk=160（诊断日志实测）；传给映射函数仅作对照，不参与判定 */
#define TEST_CHUNK 160U

/**
 * 模拟真实链路：feed() 原始返回值 → afe_feed_ret_to_err() → 决策器输入。
 * 成功必须走 raw>0（如真机的 160），失败走 raw<=0 —— 不再是"注入 APP_OK=0"。
 */
static app_err_t feed_ret(int raw)
{
    return afe_feed_ret_to_err(raw, TEST_CHUNK);
}

#define FEED_OK   feed_ret(160)  /* 真机：成功写入 160 样本 */
#define FEED_FAIL feed_ret(-1)   /* 失败：raw<=0 */

/** 0. 核心回归：feed() 原始返回值 → app_err_t 的映射契约 */
static void test_feed_ret_mapping(void)
{
    t_begin("voice_feed / feed() 原始返回值映射（真根因回归）");

    /* 官方契约：@return The size of input，成功返回写入样本数（正数）。
     * 单位可能 samples(=chunk) 或 bytes(=chunk×2)，一律 >0 判成功，
     * 绝不硬编码 ==chunk（==160 会在按 bytes 返回 320 时再次判反）。 */
    t_eq_int((long)afe_feed_ret_to_err(160, TEST_CHUNK), (long)APP_OK,
             "raw=160(samples) → OK");
    t_eq_int((long)afe_feed_ret_to_err(320, TEST_CHUNK), (long)APP_OK,
             "raw=320(bytes) → OK");
    t_eq_int((long)afe_feed_ret_to_err(1, TEST_CHUNK), (long)APP_OK,
             "raw=1(最小正数) → OK");
    t_eq_int((long)afe_feed_ret_to_err(0, TEST_CHUNK), (long)APP_ERR_AFE,
             "raw=0 → AFE");
    t_eq_int((long)afe_feed_ret_to_err(-1, TEST_CHUNK), (long)APP_ERR_AFE,
             "raw=-1 → AFE");
    t_eq_int((long)afe_feed_ret_to_err(-302, TEST_CHUNK), (long)APP_ERR_AFE,
             "raw=-302 → AFE");

    /* chunk 不参与判定：单位未定，换 chunk 或传 0 结论都不变 */
    t_eq_int((long)afe_feed_ret_to_err(160, 0U), (long)APP_OK,
             "chunk=0 不影响 >0 判定");
    t_eq_int((long)afe_feed_ret_to_err(160, 512U), (long)APP_OK,
             "chunk=512 不影响 >0 判定");

    /* 旧实现的错误映射在这里必须被挡住：raw=160 绝不能映射成 APP_ERR_AFE */
    t_true(afe_feed_ret_to_err(160, TEST_CHUNK) != APP_ERR_AFE,
           "raw=160 不得再被误判成 APP_ERR_AFE（旧 bug）");
}

/** 1. 单次成功 → consume，失败计数清零 */
static void test_success(void)
{
    t_begin("voice_feed / feed 成功");

    voice_feed_gate_t g;
    voice_feed_gate_init(&g);

    /* 初始统计全零 */
    t_eq_int((long)g.fail_streak, 0, "初始 streak=0");
    t_eq_int((long)g.feed_total, 0, "初始 total=0");

    t_true(voice_feed_on_attempt(&g, FEED_OK) == VFD_CONSUME, "raw>0 → CONSUME");
    t_eq_int((long)g.feed_total, 1, "total=1");
    t_eq_int((long)g.feed_fail, 0, "fail=0");
    t_eq_int((long)g.fail_streak, 0, "streak 仍 0");
    t_eq_int((long)g.reset_count, 0, "无 reset");
}

/** 2. feed 失败 → HOLD（不 consume），连续失败累加；成功即清零 */
static void test_hold_and_recover(void)
{
    t_begin("voice_feed / 失败 HOLD 后可恢复");

    voice_feed_gate_t g;
    voice_feed_gate_init(&g);

    /* feed 失败 = 原始返回值 <=0（0 或负）。注意不再是"注入 APP_ERR_AFE"，
     * 更不是把 -302 当成"环满被拒" —— 那正是被证伪的旧结论。 */
    t_true(voice_feed_on_attempt(&g, FEED_FAIL) == VFD_HOLD, "raw<=0 → HOLD（不 consume）");
    t_eq_int((long)g.fail_streak, 1, "streak=1");
    t_eq_int((long)g.feed_fail, 1, "fail=1");

    t_true(voice_feed_on_attempt(&g, feed_ret(0)) == VFD_HOLD, "raw=0 → 仍 HOLD");
    t_eq_int((long)g.fail_streak, 2, "streak=2");
    t_eq_int((long)g.reset_count, 0, "未达阈值不 reset");

    /* 关键：一次成功就把连续失败清零 —— 偶发抖动不该攒成 reset */
    t_true(voice_feed_on_attempt(&g, FEED_OK) == VFD_CONSUME, "raw>0 → CONSUME（恢复）");
    t_eq_int((long)g.fail_streak, 0, "成功后 streak 清零");
    t_eq_int((long)g.feed_total, 3, "total=3");
    t_eq_int((long)g.feed_fail, 2, "fail 累计仍 2");
    t_eq_int((long)g.reset_count, 0, "全程未 reset");
}

/** 3. 连续失败达阈值 → RESET_ABORT，且计数归零避免连锁 reset */
static void test_reset_threshold(void)
{
    t_begin("voice_feed / 连续失败达阈值 reset");

    voice_feed_gate_t g;
    voice_feed_gate_init(&g);

    voice_feed_decision_t d = VFD_CONSUME;
    /* 阈值前一次必须还是 HOLD */
    for (uint32_t i = 0U; i < VOICE_FEED_RESET_THRESHOLD - 1U; i++) {
        d = voice_feed_on_attempt(&g, FEED_FAIL);
        t_true(d == VFD_HOLD, "阈值前 → HOLD");
    }
    t_eq_int((long)g.reset_count, 0, "阈值前无 reset");

    /* 达阈值那一次 → RESET_ABORT */
    d = voice_feed_on_attempt(&g, FEED_FAIL);
    t_true(d == VFD_RESET_ABORT, "达阈值 → RESET_ABORT");
    t_eq_int((long)g.reset_count, 1, "reset_count=1");
    t_eq_int((long)g.fail_streak, 0, "reset 后 streak 归零（不连锁）");

    /* reset 之后再来一次成功，应正常恢复 */
    t_true(voice_feed_on_attempt(&g, FEED_OK) == VFD_CONSUME, "reset 后 raw>0 → CONSUME");
    t_eq_int((long)g.reset_count, 1, "reset 不再增加");
}

/** 4. 交替失败/成功永不触发 reset（颤振不应误伤正在识别的唤醒词） */
static void test_alternating_no_reset(void)
{
    t_begin("voice_feed / 交替失败不误 reset");

    voice_feed_gate_t g;
    voice_feed_gate_init(&g);

    /* 交替 20 次：每次失败都被随后的成功清零，streak 永远到不了阈值 */
    for (uint32_t i = 0U; i < 20U; i++) {
        t_true(voice_feed_on_attempt(&g, FEED_FAIL) == VFD_HOLD, "交替：raw<=0 → HOLD");
        t_true(voice_feed_on_attempt(&g, FEED_OK) == VFD_CONSUME, "交替：raw>0 → CONSUME");
    }
    t_eq_int((long)g.feed_total, 40, "total=40");
    t_eq_int((long)g.feed_fail, 20, "fail=20");
    t_eq_int((long)g.reset_count, 0, "颤振全程不 reset");
}

/** 5. 防御：NULL gate 必须返回 RESET_ABORT，绝不能假装成功（否则静默丢音频） */
static void test_null_guard(void)
{
    t_begin("voice_feed / 空指针防御");
    t_true(voice_feed_on_attempt(NULL, FEED_OK) == VFD_RESET_ABORT, "NULL → RESET_ABORT");
}

/** 6. init 可重入：重复初始化把统计清零 */
static void test_reinit(void)
{
    t_begin("voice_feed / 重复初始化");
    voice_feed_gate_t g;
    voice_feed_gate_init(&g);
    (void)voice_feed_on_attempt(&g, FEED_FAIL);
    (void)voice_feed_on_attempt(&g, FEED_FAIL);
    t_eq_int((long)g.feed_total, 2, "init 前 total=2");

    voice_feed_gate_init(&g);
    t_eq_int((long)g.feed_total, 0, "重新 init 后 total=0");
    t_eq_int((long)g.feed_fail, 0, "重新 init 后 fail=0");
    t_eq_int((long)g.fail_streak, 0, "重新 init 后 streak=0");
    t_eq_int((long)g.reset_count, 0, "重新 init 后 reset=0");
}

int main(void)
{
    test_feed_ret_mapping();
    test_success();
    test_hold_and_recover();
    test_reset_threshold();
    test_alternating_no_reset();
    test_null_guard();
    test_reinit();
    return t_summary();
}
