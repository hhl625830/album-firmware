/**
 * t_pair_flow.c — 配对状态机单测
 *
 * 重点不是"能不能输 6 个数字"，而是三个人最容易踩的边界：
 *   1. 网络失败 vs 服务端拒绝 —— 前者保留输入且不计数，后者清输入并累加；
 *   2. 在途期间不许改输入 —— 否则回来的结果对不上发出去的码；
 *   3. uint32 毫秒时基回绕 —— 第 50 天后锁定与空闲清空必须仍然正确。
 */
#include "pair_flow.h"
#include "t.h"

#include <stdint.h>

static void type_str(pair_flow_t *f, const char *s, uint32_t now)
{
    for (const char *p = s; *p != '\0'; p++) {
        (void)pair_flow_digit(f, *p, now);
    }
}

int main(void)
{
    t_begin("pair_flow");

    pair_flow_t f;

    /* ---------- 1. 初始态 ---------- */
    pair_flow_init(&f);
    t_eq_int(f.state, PAIR_STATE_IDLE, "1.1 初始为空态");
    t_eq_int(pair_flow_entered(&f), 0, "1.2 初始 0 位");
    t_eq_str(pair_flow_hint(&f), "请输入配对码", "1.3 空态提示");
    t_true(pair_flow_code(&f) == NULL, "1.4 未输满时不给码");
    t_true(pair_flow_can_edit(&f, 0), "1.5 空态可编辑");

    /* ---------- 2. 输入 ---------- */
    t_true(!pair_flow_digit(&f, '1', 100), "2.1 第 1 位不触发提交");
    t_eq_int(f.state, PAIR_STATE_TYPING, "2.2 1~5 位为 TYPING");
    t_eq_int(pair_flow_entered(&f), 1, "2.3 已输入 1 位");
    t_eq_str(pair_flow_hint(&f), "请输入 6 位配对码", "2.4 输入中提示");

    type_str(&f, "2345", 200);
    t_eq_int(f.len, 5, "2.5 累计 5 位");
    t_true(pair_flow_code(&f) == NULL, "2.6 5 位时仍不给码");

    t_true(pair_flow_digit(&f, '6', 300), "2.7 第 6 位立刻触发提交（不要求另按确认）");
    t_eq_int(f.state, PAIR_STATE_READY, "2.8 输满为 READY");
    t_eq_str(pair_flow_code(&f), "123456", "2.9 码内容与输入顺序一致");

    /* 第 7 位不能悄悄覆盖第 1 位 */
    t_true(!pair_flow_digit(&f, '7', 400), "2.10 满位后按键被忽略");
    t_eq_str(pair_flow_code(&f), "123456", "2.11 满位后码不变");

    /* ---------- 3. 非数字一律忽略 ---------- */
    {
        pair_flow_t g;
        pair_flow_init(&g);
        const char junk[] = {'a', 'Z', ' ', '-', '+', '\n', '#', '\0'};
        for (size_t i = 0; i < sizeof(junk); i++) {
            t_true(!pair_flow_digit(&g, junk[i], 10), "3.1 非数字不产生输入");
        }
        t_eq_int(g.len, 0, "3.2 非数字后仍 0 位");
        t_eq_int(g.state, PAIR_STATE_IDLE, "3.3 非数字不改变状态");
    }

    /* ---------- 4. 退格与清空 ---------- */
    t_true(pair_flow_backspace(&f, 500), "4.1 退格成功");
    t_eq_int(f.state, PAIR_STATE_TYPING, "4.2 退格回 TYPING");
    t_eq_int(f.len, 5, "4.3 退格后 5 位");
    t_true(pair_flow_code(&f) == NULL, "4.4 退格后不再可提交");
    pair_flow_clear(&f);
    t_eq_int(f.state, PAIR_STATE_IDLE, "4.5 清空回空态");
    t_true(!pair_flow_backspace(&f, 600), "4.6 空态退格无效");

    /* ---------- 5. 提交闸门 ---------- */
    pair_flow_init(&f);
    type_str(&f, "12345", 100);
    t_eq_int(pair_flow_can_submit(&f, 100, NULL), PAIR_SUBMIT_INCOMPLETE, "5.1 未满不可提交");

    t_true(pair_flow_digit(&f, '6', 100), "5.2 输满");
    t_eq_int(pair_flow_can_submit(&f, 100, NULL), PAIR_SUBMIT_OK, "5.3 输满可提交");

    pair_flow_mark_claiming(&f, 1000);
    t_eq_int(f.state, PAIR_STATE_CLAIMING, "5.4 进入在途");
    {
        uint32_t wait = 0;
        t_eq_int(pair_flow_can_submit(&f, 1000, &wait), PAIR_SUBMIT_BUSY, "5.5 在途不可重发");
        t_eq_int(wait, PAIR_CLAIM_TIMEOUT_MS, "5.6 给出建议等待时长");
    }
    t_true(!pair_flow_can_edit(&f, 1000), "5.7 在途不接受编辑");
    t_true(!pair_flow_digit(&f, '9', 1000), "5.8 在途按键被忽略");
    t_true(!pair_flow_backspace(&f, 1000), "5.9 在途退格被忽略");
    pair_flow_clear(&f);
    t_eq_str(pair_flow_code(&f), "123456", "5.10 在途清空被忽略（码必须与请求一致）");

    /* ---------- 6. 在途超时降级为网络失败 ---------- */
    t_true(!pair_flow_tick(&f, 1000 + PAIR_CLAIM_TIMEOUT_MS - 1), "6.1 未到超时不动作");
    t_true(pair_flow_tick(&f, 1000 + PAIR_CLAIM_TIMEOUT_MS), "6.2 到超时状态改变");
    t_eq_int(f.state, PAIR_STATE_READY, "6.3 超时后回到可提交");
    t_eq_str(pair_flow_code(&f), "123456", "6.4 超时后输入仍在");
    t_eq_str(pair_flow_hint(&f), "网络不通，请重试", "6.5 超时提示为网络问题");
    t_eq_int(f.fails, 0, "6.6 超时不计失败次数");
    t_eq_int(pair_flow_can_submit(&f, 1000 + PAIR_CLAIM_TIMEOUT_MS, NULL), PAIR_SUBMIT_OK,
             "6.7 超时后可立即重发");

    /* ---------- 7. 成功 ---------- */
    pair_flow_on_result(&f, PAIR_RESULT_OK, 20000);
    t_eq_int(f.state, PAIR_STATE_BOUND, "7.1 成功进入已绑定");
    t_eq_int(pair_flow_entered(&f), 0, "7.2 成功后输入清空");
    t_eq_str(pair_flow_hint(&f), "配对成功", "7.3 成功提示");
    t_eq_int(pair_flow_can_submit(&f, 20000, NULL), PAIR_SUBMIT_BOUND, "7.4 已绑定不再提交");
    t_true(!pair_flow_digit(&f, '1', 20000), "7.5 已绑定后按键无效果");
    t_true(!pair_flow_can_edit(&f, 20000), "7.6 已绑定后不可编辑");

    /* ---------- 8. 服务端拒绝：清输入 + 计数 ---------- */
    pair_flow_init(&f);
    type_str(&f, "000000", 100);
    pair_flow_on_result(&f, PAIR_RESULT_CODE_NOT_FOUND, 100);
    t_eq_int(f.state, PAIR_STATE_IDLE, "8.1 码不存在 → 回空态");
    t_eq_int(f.len, 0, "8.2 码不存在 → 清空输入（那个码再按也不会成功）");
    t_eq_int(f.fails, 1, "8.3 码不存在 → 计数 +1");
    t_eq_str(pair_flow_hint(&f), "配对码不对，请重新输入", "8.4 码不存在文案");

    type_str(&f, "111111", 200);
    pair_flow_on_result(&f, PAIR_RESULT_CODE_USED, 200);
    t_eq_int(f.fails, 2, "8.5 码已被使用 → 计数继续累加");
    t_eq_str(pair_flow_hint(&f), "这个码已被其他设备用过，请重新生成", "8.6 码已被使用文案");

    type_str(&f, "222222", 300);
    pair_flow_on_result(&f, PAIR_RESULT_CODE_EXPIRED, 300);
    t_eq_str(pair_flow_hint(&f), "配对码已过期，请重新生成", "8.7 码过期文案");
    t_eq_int(f.fails, 3, "8.8 码过期 → 计数 3");

    /* ---------- 9. 连续拒绝触发冷却 ---------- */
    type_str(&f, "333333", 400);
    pair_flow_on_result(&f, PAIR_RESULT_CODE_NOT_FOUND, 400);
    t_eq_int(f.state, PAIR_STATE_IDLE, "9.1 第 4 次失败仍未锁定");
    type_str(&f, "444444", 500);
    pair_flow_on_result(&f, PAIR_RESULT_CODE_NOT_FOUND, 500);
    t_eq_int(f.state, PAIR_STATE_LOCKED, "9.2 第 5 次失败进入冷却");
    t_eq_str(pair_flow_hint(&f), "尝试次数过多，请稍后再试", "9.3 冷却文案");
    {
        uint32_t wait = 0;
        t_eq_int(pair_flow_can_submit(&f, 500, &wait), PAIR_SUBMIT_LOCKED, "9.4 冷却中不可提交");
        t_eq_int(wait, PAIR_LOCK_MS, "9.5 等待时长为锁定时长");
    }
    t_true(!pair_flow_digit(&f, '1', 500), "9.6 冷却中按键被忽略");
    t_true(!pair_flow_tick(&f, 500 + PAIR_LOCK_MS - 1), "9.7 未到期不解除");
    t_true(pair_flow_tick(&f, 500 + PAIR_LOCK_MS), "9.8 到期解除");
    t_eq_int(f.state, PAIR_STATE_IDLE, "9.9 解除后回空态");
    t_eq_int(f.fails, 0, "9.10 解除后失败计数归零");
    t_eq_str(pair_flow_hint(&f), "请输入配对码", "9.11 解除后提示复位");

    /* ---------- 10. 网络失败：保留输入、不计失败 ---------- */
    pair_flow_init(&f);
    type_str(&f, "654321", 100);
    for (int i = 0; i < 10; i++) {
        pair_flow_mark_claiming(&f, (uint32_t)(1000 + i * 20000));
        pair_flow_on_result(&f, PAIR_RESULT_NET, (uint32_t)(1000 + i * 20000));
    }
    t_eq_int(f.fails, 0, "10.1 10 次网络失败也不累计失败次数（网差不该锁人）");
    t_eq_int(f.state, PAIR_STATE_READY, "10.2 网络失败后可立即重试");
    t_eq_str(pair_flow_code(&f), "654321", "10.3 网络失败保留输入（服务端可能已消费该码）");
    t_eq_str(pair_flow_hint(&f), "网络不通，请重试", "10.4 网络失败文案");

    /* ---------- 11. 限流：保留输入但等一会儿 ---------- */
    pair_flow_on_result(&f, PAIR_RESULT_RATE_LIMITED, 30000);
    t_eq_int(f.state, PAIR_STATE_LOCKED, "11.1 限流进入冷却");
    t_eq_str(pair_flow_code(&f), "654321", "11.2 限流保留输入（码可能仍有效）");
    t_eq_int(f.fails, 0, "11.3 限流不计入猜码次数");
    pair_flow_tick(&f, 30000 + PAIR_LOCK_MS);
    t_eq_str(pair_flow_code(&f), "654321", "11.4 冷却结束后输入仍可重试");

    /* ---------- 12. 契约违约：清输入但不惩罚用户 ---------- */
    pair_flow_on_result(&f, PAIR_RESULT_MALFORMED, 100000);
    t_eq_int(f.state, PAIR_STATE_IDLE, "12.1 缺字段 → 回空态");
    t_eq_int(f.len, 0, "12.2 缺字段 → 清空输入");
    t_eq_int(f.fails, 0, "12.3 服务端违约不计入用户失败");
    t_eq_str(pair_flow_hint(&f), "服务异常，请稍后再试", "12.4 违约文案");

    /* ---------- 13. 输入空闲自动清空 ---------- */
    {
        pair_flow_t g;
        pair_flow_init(&g);
        type_str(&g, "123", 1000);
        t_true(!pair_flow_tick(&g, 1000 + PAIR_IDLE_CLEAR_MS - 1), "13.1 未到空闲阈值不清空");
        t_true(pair_flow_tick(&g, 1000 + PAIR_IDLE_CLEAR_MS), "13.2 到阈值清空");
        t_eq_int(g.state, PAIR_STATE_IDLE, "13.3 清空后回空态");
        t_eq_int(g.len, 0, "13.4 位数归零");
    }
    {
        /* 中途按键会刷新计时：不该在用户还在输的时候清掉 */
        pair_flow_t g;
        pair_flow_init(&g);
        type_str(&g, "12", 1000);
        type_str(&g, "3", 1000 + PAIR_IDLE_CLEAR_MS - 1);
        t_true(!pair_flow_tick(&g, 1000 + PAIR_IDLE_CLEAR_MS), "13.5 按键刷新空闲计时");
        t_eq_int(g.len, 3, "13.6 输入保留");
    }

    /* ---------- 14. 毫秒时基回绕 ---------- */
    {
        pair_flow_t g;
        pair_flow_init(&g);
        const uint32_t near_wrap = 0xFFFFFFFFu - 1000u;
        type_str(&g, "123456", near_wrap);
        pair_flow_mark_claiming(&g, near_wrap);
        pair_flow_on_result(&g, PAIR_RESULT_RATE_LIMITED, near_wrap); /* lock_until 跨过 0 */
        t_eq_int(g.state, PAIR_STATE_LOCKED, "14.1 回绕前锁定");
        t_true(!pair_flow_tick(&g, 0), "14.2 回绕后仍在锁定期内");
        /* near_wrap + 60000 对 2^32 取模 = 58999 */
        t_true(!pair_flow_tick(&g, 58998), "14.3 差 1ms 仍锁定");
        t_true(pair_flow_tick(&g, 58999), "14.4 到期正确解除（回绕不误判）");
        t_eq_int(g.state, PAIR_STATE_READY, "14.5 解除后仍在可提交态");
    }

    /* ---------- 15. 空闲清空在回绕处同样成立 ---------- */
    {
        pair_flow_t g;
        pair_flow_init(&g);
        const uint32_t near_wrap = 0xFFFFFFFFu - 100u;
        type_str(&g, "999", near_wrap);
        t_true(!pair_flow_tick(&g, 1000), "15.1 回绕后 1.1s 未到清空阈值");
        t_true(pair_flow_tick(&g, 1000 + (PAIR_IDLE_CLEAR_MS - 200)), "15.2 回绕后到阈值清空");
    }

    /* ---------- 16. 整串写码（蓝牙通道） ----------
     * 触屏是逐位敲，蓝牙是一次给整串。两条路必须收敛到同一个状态机 ——
     * 所以这里验的不是"能存下 6 个字符"，而是"非法输入一律整串拒绝、不做静默修正"，
     * 以及"在途/已锁定时不许覆盖"。上游（小程序/固件 GATT）都可能拼错，
     * 静默修正会让一个拼错的码变成另一个合法码，用户看到的是"配对成功但绑错设备"。 */
    {
        pair_flow_t g;
        pair_flow_init(&g);

        t_true(pair_flow_set_code(&g, "123456", 100), "16.1 合法整串接受");
        t_eq_int(g.state, PAIR_STATE_READY, "16.2 直接进可提交态");
        t_eq_int(pair_flow_entered(&g), PAIR_CODE_LEN, "16.3 位数已满");
        t_eq_str(pair_flow_code(&g), "123456", "16.4 存的码与写入的一致");
        t_true(pair_flow_can_edit(&g, 100), "16.5 满码仍可编辑（用户可以改）");

        t_eq_int(pair_flow_can_submit(&g, 100, NULL), PAIR_SUBMIT_OK, "16.6 满码可提交");
    }

    {
        pair_flow_t g;
        pair_flow_init(&g);

        /* 长度：短一位、长一位都拒绝。长度不对是最常见的"上游拼错" */
        t_true(!pair_flow_set_code(&g, "12345", 100), "16.7 5 位拒绝");
        t_true(!pair_flow_set_code(&g, "1234567", 100), "16.8 7 位拒绝");
        t_true(!pair_flow_set_code(&g, "", 100), "16.9 空串拒绝");
        t_eq_int(g.state, PAIR_STATE_IDLE, "16.10 被拒后状态不被污染");
        t_eq_int(pair_flow_entered(&g), 0, "16.11 被拒后一位都没存");

        /* 字符集：非数字整串拒绝，不跳过、不替换 */
        t_true(!pair_flow_set_code(&g, "12a456", 100), "16.12 含字母拒绝");
        t_true(!pair_flow_set_code(&g, "12 456", 100), "16.13 含空格拒绝");
        t_true(!pair_flow_set_code(&g, "-12345", 100), "16.14 含负号拒绝");
        t_true(!pair_flow_set_code(&g, "12345\n", 100), "16.15 含换行拒绝（BLE 分片常带）");
        t_eq_int(pair_flow_entered(&g), 0, "16.16 全被拒后仍未存任何字符");

        /* 全角数字：中文输入法下极易发生，截断成单字节后既不是 ASCII 数字也不合法 */
        t_true(!pair_flow_set_code(&g, "１２３４５６", 100), "16.17 全角数字拒绝");
    }

    {
        /* 空指针不该崩：GATT 层拼包失败时可能传进来 */
        pair_flow_t g;
        pair_flow_init(&g);
        t_true(!pair_flow_set_code(NULL, "123456", 100), "16.18 f 为 NULL 返回 false");
        t_true(!pair_flow_set_code(&g, NULL, 100), "16.19 code 为 NULL 返回 false");
    }

    {
        /* 在途 / 已绑定 / 锁定：一律不许覆盖。overwrite 会让"回来的结果对不上发出去的码" */
        pair_flow_t g;
        pair_flow_init(&g);
        t_true(pair_flow_set_code(&g, "111111", 100), "16.20 先写一个合法码");
        pair_flow_mark_claiming(&g, 100);
        t_eq_int(g.state, PAIR_STATE_CLAIMING, "16.21 进入在途");
        t_true(!pair_flow_set_code(&g, "222222", 200), "16.22 在途拒绝覆盖");
        t_eq_str(pair_flow_code(&g), "111111", "16.23 码仍是发出去那一串");

        pair_flow_t h;
        pair_flow_init(&h);
        (void)pair_flow_set_code(&h, "111111", 100);
        pair_flow_mark_claiming(&h, 100);
        pair_flow_on_result(&h, PAIR_RESULT_OK, 200);
        t_eq_int(h.state, PAIR_STATE_BOUND, "16.24 已绑定");
        t_true(!pair_flow_set_code(&h, "222222", 300), "16.25 已绑定拒绝覆盖（换设备得先解绑）");
    }

    {
        /* 锁定期内整串写码同样要被挡住：否则蓝牙成了绕过失败次数的后门 */
        pair_flow_t g;
        pair_flow_init(&g);
        (void)pair_flow_set_code(&g, "111111", 100);
        pair_flow_mark_claiming(&g, 100);
        pair_flow_on_result(&g, PAIR_RESULT_RATE_LIMITED, 200);
        t_eq_int(g.state, PAIR_STATE_LOCKED, "16.26 触发锁定");
        t_true(!pair_flow_set_code(&g, "222222", 300), "16.27 锁定期内拒绝写码");
        t_true(pair_flow_set_code(&g, "222222", 200 + 60001), "16.28 锁定到期后可以写");
        t_eq_str(pair_flow_code(&g), "222222", "16.29 到期后存的是新码");
    }

    {
        /* 逐位敲到一半再整串覆盖：蓝牙补全应该能直接顶掉半截输入 */
        pair_flow_t g;
        pair_flow_init(&g);
        type_str(&g, "12", 100);
        t_eq_int(g.state, PAIR_STATE_TYPING, "16.30 逐位敲了 2 位");
        t_true(pair_flow_set_code(&g, "654321", 200), "16.31 整串覆盖半截输入");
        t_eq_str(pair_flow_code(&g), "654321", "16.32 整串生效");
        t_eq_int(g.state, PAIR_STATE_READY, "16.33 直接可提交");
    }

    return t_summary();
}
