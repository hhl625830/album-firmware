/**
 * t_photo_retry.c — 主图加载失败有界重试的 host 断言
 *
 * 覆盖真机 2026-12-17 的「照片无法显示」：SD 读扇区 DMA 在内部 RAM 低谷失败后，
 * 要能自动重试并在成功时恢复显示，而不是永久停在失败文案上。
 */
#include "t.h"

#include "photo_retry.h"

int main(void)
{
    t_begin("photo_retry / 有界重试决策");

    /* ---- 空闲态：未排重试，永不到点 ---- */
    photo_retry_t r;
    photo_retry_reset(&r);
    t_eq_int((long)r.at_ms, 0, "reset 后 at_ms=0");
    t_eq_int((long)r.n, 0, "reset 后 n=0");
    t_true(!(photo_retry_is_due(&r, 0U)), "空闲态 0ms 不到点");
    t_true(!(photo_retry_is_due(&r, 0xFFFFFFFFU)), "空闲态任意时刻都不到点");

    /* ---- 瞬时失败：排一次延时重试，到点前不出手 ---- */
    const uint32_t t0 = 25000U;
    t_true(photo_retry_on_fail(&r, (int)APP_ERR_NOT_CACHED, t0), "读盘 IO 失败可重试");
    t_eq_int((long)r.n, 1, "已排 1 次");
    t_eq_int((long)r.at_ms, (long)(t0 + PHOTO_RETRY_DELAY_MS), "到点 = now + DELAY");
    t_true(!(photo_retry_is_due(&r, t0)), "当拍不到点（本拍先不重试）");
    t_true(!(photo_retry_is_due(&r, t0 + PHOTO_RETRY_DELAY_MS - 1U)), "差 1ms 不到点");
    t_true(photo_retry_is_due(&r, t0 + PHOTO_RETRY_DELAY_MS), "到点即真");
    t_true(photo_retry_is_due(&r, t0 + PHOTO_RETRY_DELAY_MS + 1000U), "过点后仍为真直到状态更新");

    /* ---- 成功：reset 后不再到点 ---- */
    photo_retry_reset(&r);
    t_true(!(photo_retry_is_due(&r, t0 + PHOTO_RETRY_DELAY_MS)), "成功后清掉待办");

    /* ---- 解码失败：不可重试（图坏，再试无意义）---- */
    t_true(!(photo_retry_on_fail(&r, (int)APP_ERR_DECODE, t0)), "APP_ERR_DECODE 直接放弃");
    t_eq_int((long)r.at_ms, 0, "放弃后无待办");
    t_eq_int((long)r.n, 0, "放弃后计数清零");

    /* ---- 其余错误都可重试（NO_MEM / NOT_CACHED / IO）---- */
    t_true(photo_retry_on_fail(&r, (int)APP_ERR_NO_MEM, t0), "NO_MEM 可重试");
    photo_retry_reset(&r);
    t_true(photo_retry_on_fail(&r, (int)APP_ERR_IO, t0), "IO 可重试");
    photo_retry_reset(&r);

    /* ---- 有界：最多 PHOTO_RETRY_MAX 次，之后放弃并清状态 ---- */
    uint32_t now = t0;
    int ok = 0;
    for (unsigned i = 0; i < PHOTO_RETRY_MAX; i++) {
        if (photo_retry_on_fail(&r, (int)APP_ERR_NOT_CACHED, now)) {
            ok++;
        }
        now += PHOTO_RETRY_DELAY_MS;
    }
    t_eq_int(ok, (long)PHOTO_RETRY_MAX, "前 MAX 次都返回可重试");
    t_true(!(photo_retry_on_fail(&r, (int)APP_ERR_NOT_CACHED, now)), "第 MAX+1 次放弃");
    t_eq_int((long)r.n, 0, "放弃后计数清零");
    t_true(!(photo_retry_is_due(&r, now + 1U)), "放弃后不再到点");

    /* ---- 时间回绕（uint32 差值）：now 接近 UINT32_MAX 时仍正确 ---- */
    photo_retry_reset(&r);
    const uint32_t near = 0xFFFFFF00U;
    t_true(photo_retry_on_fail(&r, (int)APP_ERR_NO_MEM, near), "回绕前失败可重试");
    t_eq_int((long)r.at_ms, (long)(near + PHOTO_RETRY_DELAY_MS), "at_ms 自然回绕到小数值");
    t_true(r.at_ms < near, "确实发生了回绕（构造用例有效）");
    t_true(!(photo_retry_is_due(&r, near + PHOTO_RETRY_DELAY_MS - 1U)), "回绕差 1ms 不到点");
    t_true(photo_retry_is_due(&r, near + PHOTO_RETRY_DELAY_MS), "回绕后到点即真");

    /* 极端：now 恰好让 at_ms 算成 0 → 哨兵被占，改记 1 */
    photo_retry_reset(&r);
    const uint32_t wrap0 = (uint32_t)(0U - PHOTO_RETRY_DELAY_MS);
    t_true(photo_retry_on_fail(&r, (int)APP_ERR_NO_MEM, wrap0), "可重试");
    t_eq_int((long)r.at_ms, 1, "at_ms 撞 0 时改记 1，保持「有待办」语义");

    /* ---- NULL 保护 ---- */
    t_true(!(photo_retry_on_fail(NULL, (int)APP_ERR_NO_MEM, t0)), "空指针返回不可重试");
    t_true(!(photo_retry_is_due(NULL, t0)), "空指针不到点");
    photo_retry_reset(NULL); /* 不崩即可 */

    return t_summary();
}
