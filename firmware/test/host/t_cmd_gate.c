/**
 * t_cmd_gate.c — 命令准入闸门测试
 *
 * 这个模块的错法都很"安静"：多执行一条命令＝照片闪一下，少执行一条＝相框永远在想。
 * 所以每个判定都要有正反两条断言。
 */
#include "t.h"

#include "cmd_gate.h"

static void test_first_and_dup(void)
{
    cmd_gate_reset();

    t_eq_int(cmd_gate_admit(1, "c-1"), CMD_GATE_ACCEPT, "1.1 首条命令被接受");
    t_eq_int(cmd_gate_admit(1, "c-1"), CMD_GATE_DUP, "1.2 同 id 重复投递被去重");
    t_eq_int(cmd_gate_admit(2, "c-1"), CMD_GATE_DUP, "1.3 同 id 换了 generation 仍是重复（id 才是身份）");

    t_ok(cmd_gate_seen("c-1"), "1.4 窗口内可查到已执行 id", NULL);
    t_ok(!cmd_gate_seen("c-x"), "1.5 未执行过的 id 查不到", NULL);
}

static void test_generation_monotonic(void)
{
    cmd_gate_reset();

    t_eq_int(cmd_gate_admit(5, "a"), CMD_GATE_ACCEPT, "2.1 接受 gen=5");
    t_eq_int(cmd_gate_floor() == 5, 1, "2.2 floor 推进到 5");

    t_eq_int(cmd_gate_admit(4, "b"), CMD_GATE_STALE, "2.3 gen 回退 → STALE");
    t_eq_int(cmd_gate_floor() == 5, 1, "2.4 STALE 不改变 floor");

    t_eq_int(cmd_gate_admit(5, "c"), CMD_GATE_ACCEPT, "2.5 同 gen 不同 id 必须执行（一批多条）");
    t_eq_int(cmd_gate_floor() == 5, 1, "2.6 同 gen 不推进 floor");

    t_eq_int(cmd_gate_admit(6, "d"), CMD_GATE_ACCEPT, "2.7 gen 前进");
    t_eq_int(cmd_gate_floor() == 6, 1, "2.8 floor 推进到 6");

    t_eq_int(cmd_gate_admit(0, "e"), CMD_GATE_STALE, "2.9 重启后先收到旧 gen（0）→ STALE");
}

static void test_batch(void)
{
    /* 服务端一次 pending 最多 20 条，这里模拟一整个合法批次 */
    cmd_gate_reset();
    int accepted = 0;
    for (int i = 0; i < 20; i++) {
        char id[16];
        snprintf(id, sizeof(id), "cmd-%02d", i);
        if (cmd_gate_admit((uint64_t)i + 1, id) == CMD_GATE_ACCEPT) {
            accepted++;
        }
    }
    t_eq_int(accepted, 20, "3.1 单调递增的整批命令全部执行");

    /* 批内重复（云端重投）只执行一次 */
    cmd_gate_reset();
    accepted = 0;
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 3; i++) {
            char id[16];
            snprintf(id, sizeof(id), "dup-%d", i);
            if (cmd_gate_admit((uint64_t)i + 1, id) == CMD_GATE_ACCEPT) {
                accepted++;
            }
        }
    }
    t_eq_int(accepted, 3, "3.2 三轮重投只执行 3 条");
}

static void test_window_rotation(void)
{
    cmd_gate_reset();
    for (uint32_t i = 0; i < CMD_GATE_WINDOW; i++) {
        char id[16];
        snprintf(id, sizeof(id), "w-%u", (unsigned)i);
        t_eq_int(cmd_gate_admit(1, id), CMD_GATE_ACCEPT, i == 0 ? "4.1 填满窗口" : "4.x 继续填窗口");
    }
    t_eq_int(cmd_gate_window_count(), (long)CMD_GATE_WINDOW, "4.2 窗口计数到上限");

    /* 覆盖最老的一条后，它应重新可被接受（窗口是环形，不是无限去重） */
    t_eq_int(cmd_gate_admit(2, "overflow"), CMD_GATE_ACCEPT, "4.3 溢出后新命令仍可接受");
    t_ok(!cmd_gate_seen("w-0"), "4.4 最老 id 已滑出窗口", NULL);
    t_eq_int(cmd_gate_admit(2, "w-0"), CMD_GATE_ACCEPT, "4.5 滑出窗口的 id 可再次接受（环形的代价，靠 gen 兜底）");
}

static void test_invalid_ids(void)
{
    cmd_gate_reset();

    t_eq_int(cmd_gate_admit(1, NULL), CMD_GATE_INVALID, "5.1 NULL id 非法");
    t_eq_int(cmd_gate_admit(1, ""), CMD_GATE_INVALID, "5.2 空 id 非法");

    char too_long[CMD_GATE_ID_MAX + 8];
    memset(too_long, 'x', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';
    t_eq_int(cmd_gate_admit(1, too_long), CMD_GATE_INVALID, "5.3 超长 id 拒绝（拒绝优于截断导致别名）");

    char max_ok[CMD_GATE_ID_MAX];
    memset(max_ok, 'y', sizeof(max_ok) - 1);
    max_ok[sizeof(max_ok) - 1] = '\0';
    t_eq_int(cmd_gate_admit(1, max_ok), CMD_GATE_ACCEPT, "5.4 恰好 39 字符可接受");

    t_eq_int(cmd_gate_floor() == 1, 1, "5.5 非法输入不影响 floor");
}

static void test_reset_and_state_unchanged(void)
{
    cmd_gate_reset();
    for (uint32_t i = 0; i < CMD_GATE_WINDOW; i++) {
        char id[16];
        snprintf(id, sizeof(id), "r-%u", (unsigned)i);
        (void)cmd_gate_admit(3, id);
    }
    const uint8_t before = cmd_gate_window_count();

    (void)cmd_gate_admit(99, "r-0");      /* DUP */
    (void)cmd_gate_admit(1, "brand-new"); /* STALE */
    t_eq_int(cmd_gate_window_count(), (long)before, "6.1 DUP/STALE 不占用窗口槽位");
    t_eq_int(cmd_gate_floor() == 3, 1, "6.2 DUP/STALE 不推进 floor");

    cmd_gate_reset();
    t_eq_int(cmd_gate_window_count(), 0, "6.3 reset 清空窗口");
    t_eq_int(cmd_gate_floor() == 0, 1, "6.4 reset 清零 floor");
}

static void test_forget(void)
{
    cmd_gate_reset();

    /* 典型场景：命令准予执行了，但下载到一半断网 → 放弃执行且没 ack。
     * 若不移出窗口，下一轮同一条会被判 DUP、走「补 ack 止重投」分支被静默吞掉，
     * 用户在手机上看到「已排队」，相框永远不换图。 */
    t_eq_int(cmd_gate_admit(7, "job-a"), CMD_GATE_ACCEPT, "7.1 准予执行");
    t_eq_int(cmd_gate_admit(7, "job-a"), CMD_GATE_DUP, "7.2 未 forget 前重投是 DUP");

    cmd_gate_forget("job-a");
    t_true(!cmd_gate_seen("job-a"), "7.3 forget 后不在窗口");
    t_eq_int(cmd_gate_window_count(), 0, "7.4 forget 释放槽位");
    t_eq_int(cmd_gate_admit(7, "job-a"), CMD_GATE_ACCEPT, "7.5 同一 generation 可再次准予（重试）");

    /* floor 是「见过的最新代次」这个既成事实，不回退 —— 回退会让被取代的旧命令复活 */
    t_eq_int((long)cmd_gate_floor(), 7, "7.6 forget 不回退 floor");

    /* 幂等与边界 */
    cmd_gate_forget("job-a");
    cmd_gate_forget("job-a");
    cmd_gate_forget("never-seen");
    cmd_gate_forget(NULL);
    cmd_gate_forget("");
    t_eq_int(cmd_gate_window_count(), 0, "7.7 重复/NULL/未知 id 的 forget 是安全空操作");

    /* 另一条命令先被 ack 并推进 floor，旧的放弃命令再回来必须判 STALE（已被取代） */
    cmd_gate_reset();
    (void)cmd_gate_admit(10, "job-old");
    cmd_gate_forget("job-old");
    (void)cmd_gate_admit(11, "job-newer");
    t_eq_int(cmd_gate_admit(10, "job-old"), CMD_GATE_STALE, "7.8 被新命令取代后回来的旧命令判 STALE");

    cmd_gate_reset();
}

int main(void)
{
    t_begin("cmd_gate");
    test_first_and_dup();
    test_generation_monotonic();
    test_batch();
    test_window_rotation();
    test_invalid_ids();
    test_reset_and_state_unchanged();
    test_forget();
    return t_summary();
}
