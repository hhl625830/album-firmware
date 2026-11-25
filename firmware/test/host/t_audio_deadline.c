/**
 * t_audio_deadline.c — 帧节拍期限看门狗的 host 单测
 *
 * 为什么这段必须 host 测：TWDT 抓不到「迟到的帧」，而迟到/早到/降级/恢复这些边界
 * 在真机上只能靠逻辑分析仪 + 人耳听断音来验证，不可复现。这里用可复算的假时间戳
 * 序列逐帧对账，把「改阈值忘了改判断」「warmup 里误判」这类错挡在编译期之后。
 */
#include "t.h"

#include "audio_deadline.h"

/** 真机 16kHz / 20ms 帧：期望 20000us，容差 ±2000us，warmup 2，连续 5 帧降级，50 帧恢复 */
static const audio_deadline_cfg_t CFG = { 20000U, 2000U, 2U, 5U, 50U };

static void test_init_and_warmup(void)
{
    t_begin("audio_deadline / init 与 warmup");

    audio_deadline_t d;
    audio_deadline_init(&d, &CFG);

    t_true(!d.degraded, "init 后非降级");
    t_eq_int((long)d.violations, 0, "init 后违规计数为 0");
    t_true(!d.has_prev, "init 后无基准");

    /* 首帧：只建立基准 */
    t_true(!audio_deadline_observe(&d, 1000000ULL), "首帧只建基准不判定");
    t_true(d.has_prev, "首帧后已建基准");

    /* warmup=2：第 2、3 帧（即 observe 第 2、3 次）只推进基准 */
    /* 这里故意给一个巨大的迟到，warmup 阶段不得判定为违规 */
    t_true(!audio_deadline_observe(&d, 2000000ULL), "warmup 第 1 帧不判定");
    t_true(!audio_deadline_observe(&d, 4000000ULL), "warmup 第 2 帧不判定");
    t_eq_int((long)d.violations, 0, "warmup 阶段 0 违规");

    /* warmup 结束：下一帧正常 20ms 节拍，不得误判 */
    t_true(!audio_deadline_observe(&d, 4020000ULL), "warmup 后正常帧不违规");
    t_eq_int((long)d.violations, 0, "warmup 后仍 0 违规");
}

static void test_steady_no_violation(void)
{
    t_begin("audio_deadline / 稳态不误判");

    audio_deadline_t d;
    audio_deadline_init(&d, &CFG);

    uint64_t now = 5000000ULL;
    /* 首帧 + warmup 2 帧 + 正常节拍 200 帧 */
    for (int i = 0; i < 203; i++) {
        now += 20000ULL;
        (void)audio_deadline_observe(&d, now);
    }
    t_eq_int((long)d.violations, 0, "完美 20ms 节拍 0 违规");

    /* ±1ms 抖动（19000/21000 交替）在 ±2ms 容差内，不得违规 */
    audio_deadline_init(&d, &CFG);
    now = 5000000ULL;
    for (int i = 0; i < 203; i++) {
        now += (i % 2 == 0) ? 19000ULL : 21000ULL;
        (void)audio_deadline_observe(&d, now);
    }
    t_eq_int((long)d.violations, 0, "±1ms 抖动（容差内）0 违规");
}

static void test_late_early_classify(void)
{
    t_begin("audio_deadline / 迟到早到分类");

    audio_deadline_t d;
    audio_deadline_init(&d, &CFG);

    uint64_t now = 5000000ULL;
    (void)audio_deadline_observe(&d, now); /* 首帧 */
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now); /* warmup */
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now); /* warmup */

    now += 23000ULL; /* 迟到 3ms（超 +2ms） */
    (void)audio_deadline_observe(&d, now);
    now += 17000ULL; /* 早到 3ms（超 -2ms） */
    (void)audio_deadline_observe(&d, now);

    t_eq_int((long)d.late_count, 1, "迟到帧计数 1");
    t_eq_int((long)d.early_count, 1, "早到帧计数 1");
    t_eq_int((long)d.violations, 2, "违规总数 = 迟到+早到");
    t_eq_int((long)d.consecutive_violations, 2, "连续违规 2（尚未达降级阈值）");
    t_true(!d.degraded, "2 帧违规未达 5 帧降级阈值");
}

static void test_degrade_and_recover(void)
{
    t_begin("audio_deadline / 降级与恢复");

    audio_deadline_t d;
    audio_deadline_init(&d, &CFG);

    uint64_t now = 5000000ULL;
    (void)audio_deadline_observe(&d, now);
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now);
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now);

    /* 连续 5 帧迟到 5ms → 第 5 帧触发降级 */
    bool degraded = false;
    for (int i = 0; i < 5; i++) {
        now += 25000ULL;
        degraded = audio_deadline_observe(&d, now);
    }
    t_true(degraded, "连续 5 帧违规触发降级");
    t_true(d.degraded, "degraded 标志置位");
    t_eq_int((long)d.violations, 5, "5 帧违规计数");

    /* 连续 50 帧正常 → 解除降级 */
    for (int i = 0; i < 50; i++) {
        now += 20000ULL;
        degraded = audio_deadline_observe(&d, now);
    }
    t_true(!degraded, "连续 50 帧正常解除降级");
    t_true(!d.degraded, "degraded 标志复位");
    /* 累计遥测不清零 */
    t_eq_int((long)d.violations, 5, "恢复后累计违规仍保留");
}

static void test_resync(void)
{
    t_begin("audio_deadline / 重同步");

    audio_deadline_t d;
    audio_deadline_init(&d, &CFG);

    uint64_t now = 5000000ULL;
    (void)audio_deadline_observe(&d, now);
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now);
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now);
    now += 25000ULL; /* 迟到 */
    (void)audio_deadline_observe(&d, now);
    t_eq_int((long)d.violations, 1, "resync 前有 1 次违规");

    /* 停读 1 秒（开麦/读失败边界）后重同步，再读：不得把这一秒判成迟到 */
    audio_deadline_resync(&d);
    t_eq_int((long)d.violations, 1, "resync 保留累计违规");
    t_true(!d.has_prev, "resync 丢弃基准");
    t_true(!d.degraded, "resync 解除降级态");

    now += 1000000ULL; /* 1 秒后 */
    (void)audio_deadline_observe(&d, now); /* 重建基准 */
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now); /* warmup */
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now); /* warmup */
    now += 20000ULL;
    (void)audio_deadline_observe(&d, now);
    t_eq_int((long)d.violations, 1, "重同步后 1 秒间隔未误判为迟到");
}

static void test_edge_cases(void)
{
    t_begin("audio_deadline / 边界");

    audio_deadline_t d;

    /* 空指针安全 */
    audio_deadline_init(NULL, &CFG);
    audio_deadline_resync(NULL);
    t_true(!audio_deadline_observe(NULL, 0ULL), "空指针 observe 返回 false");

    /* cfg 为 NULL：全零配置，observe 只记基准不判定（不得崩、不得除零） */
    audio_deadline_init(&d, NULL);
    uint64_t now = 1000000ULL;
    for (int i = 0; i < 10; i++) {
        now += 20000ULL;
        (void)audio_deadline_observe(&d, now);
    }
    t_eq_int((long)d.violations, 0, "全零配置 0 违规（不判定）");

    /* 时间戳回绕防御：now < prev 按 delta=0 处理，判为早到而非天文数字迟到 */
    audio_deadline_init(&d, &CFG);
    (void)audio_deadline_observe(&d, 2000000ULL); /* 首帧 */
    (void)audio_deadline_observe(&d, 2020000ULL); /* warmup */
    (void)audio_deadline_observe(&d, 2040000ULL); /* warmup */
    (void)audio_deadline_observe(&d, 1000000ULL); /* 回绕：now < prev */
    t_eq_int((long)d.early_count, 1, "回绕按早到（delta=0）计 1 次，不下溢");

    /* tol >= expect：早到判定禁用，迟到判定仍工作 */
    const audio_deadline_cfg_t bad_tol = { 20000U, 30000U, 0U, 1U, 1U };
    audio_deadline_init(&d, &bad_tol);
    (void)audio_deadline_observe(&d, 0ULL);
    (void)audio_deadline_observe(&d, 1000ULL); /* delta=1000，本应早到，但 tol>=expect 禁用 */
    t_eq_int((long)d.early_count, 0, "tol>=expect 时早到判定禁用");
    t_eq_int((long)d.violations, 0, "禁用早到后 0 违规");
    (void)audio_deadline_observe(&d, 100000ULL); /* delta=99000，迟到 */
    t_eq_int((long)d.late_count, 1, "tol>=expect 时迟到判定仍工作");
}

int main(void)
{
    test_init_and_warmup();
    test_steady_no_violation();
    test_late_early_classify();
    test_degrade_and_recover();
    test_resync();
    test_edge_cases();
    return t_summary();
}
