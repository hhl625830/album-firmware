/**
 * t_browse.c — 主界面左右滑浏览缓存照片的下标推进（纯逻辑）
 *
 * 现场来源：用户在照片页左右滑十几次，固件每场手势都收到
 * （`app_touch: event=gesture … act=0 strip=0 sel=0`），但观看态的滑动判据一律
 * 返回 NONE —— 缓存里的照片在设备上没有任何入口。
 *
 * 这条链路的错法都很安静：
 *   - 环绕写错 → 第一张再往右滑到 -1，屏上什么都不变（看起来像卡住）；
 *   - 当前不在索引里时返回 -1 → 刚解绑、缓存刚淘汰过之后第一次滑动永远无效；
 *   - count==1 时也「前进」→ 下标越界或原地打转，日志里说「换了一张」而屏上没变。
 * 所以边界全部在 host 上穷举，不依赖插卡上板。
 */
#include "t.h"

#include "browse.h"

static void test_single(void)
{
    t_eq_int(browse_step(0, 0, APP_BROWSE_DIR_NEXT), -1, "0 张：无目标（NEXT）");
    t_eq_int(browse_step(0, -1, APP_BROWSE_DIR_PREV), -1, "0 张：无目标（PREV）");
    t_eq_int(browse_step(-3, 0, APP_BROWSE_DIR_NEXT), -1, "负数张：无目标");

    /* 只有一张：停在原地。返回 -1 会让「只有一张」和「没有照片」在调用方混成一件事 */
    t_eq_int(browse_step(1, 0, APP_BROWSE_DIR_NEXT), 0, "1 张：NEXT 原地");
    t_eq_int(browse_step(1, 0, APP_BROWSE_DIR_PREV), 0, "1 张：PREV 原地");
    t_eq_int(browse_step(1, -1, APP_BROWSE_DIR_NEXT), 0, "1 张且当前未知：仍回 0");
}

static void test_walk(void)
{
    /* 5 张，下标 0 是最新的 */
    t_eq_int(browse_step(5, 0, APP_BROWSE_DIR_NEXT), 1, "0 → 下一张 = 1");
    t_eq_int(browse_step(5, 3, APP_BROWSE_DIR_NEXT), 4, "3 → 下一张 = 4");
    t_eq_int(browse_step(5, 4, APP_BROWSE_DIR_NEXT), 0, "最后一张再往下一张 → 环绕到最新");
    t_eq_int(browse_step(5, 0, APP_BROWSE_DIR_PREV), 4, "最新一张再往上一张 → 环绕到最旧");
    t_eq_int(browse_step(5, 4, APP_BROWSE_DIR_PREV), 3, "4 → 上一张 = 3");
    t_eq_int(browse_step(5, 2, APP_BROWSE_DIR_PREV), 1, "2 → 上一张 = 1");

    /* 环形闭包：从任何位置出发滑 n 次都应回到原处 —— 这条能抓住「偏移一律 +1」这类错 */
    for (int start = 0; start < 5; start++) {
        int idx = start;
        for (int i = 0; i < 5; i++) {
            idx = browse_step(5, idx, APP_BROWSE_DIR_NEXT);
        }
        t_eq_int(idx, start, "NEXT 走满 n 步回到原处");
    }
    {
        int idx = 0;
        for (int i = 0; i < 5; i++) {
            idx = browse_step(5, idx, APP_BROWSE_DIR_PREV);
        }
        t_eq_int(idx, 0, "PREV 走满 n 步回到原处");
    }
}

static void test_no_current(void)
{
    /* 当前不在索引里（空当前 / 刚被淘汰 / 刚解绑清空）：两个方向各给一端。
     * 这里若返回 -1，用户会看到「滑一下没反应」，而且不知道下一该滑几下 */
    t_eq_int(browse_step(4, -1, APP_BROWSE_DIR_NEXT), 0, "当前未知：NEXT 给最新的");
    t_eq_int(browse_step(4, -1, APP_BROWSE_DIR_PREV), 3, "当前未知：PREV 给最旧的");
    t_eq_int(browse_step(4, 4, APP_BROWSE_DIR_NEXT), 0, "当前越界（=n）：按未知处理");
    t_eq_int(browse_step(4, 99, APP_BROWSE_DIR_PREV), 3, "当前远越界：仍给最旧的");
}

static void test_dir_payload(void)
{
    /* 载荷是 uint8_t，写坏了也不该退化成「滑了没反应」：非 PREV 一律当 NEXT */
    t_eq_int(browse_step(3, 1, 7), 2, "非法方向按 NEXT 处理");
    t_eq_int(browse_step(3, 1, APP_BROWSE_DIR_PREV), 0, "PREV 与非法值区分得开");

    /* 方向常量属于事件契约，值变了等于 ABI 变了 */
    t_eq_int(APP_BROWSE_DIR_PREV, 0, "方向 PREV == 0（事件载荷契约）");
    t_eq_int(APP_BROWSE_DIR_NEXT, 1, "方向 NEXT == 1（事件载荷契约）");
}

int main(void)
{
    t_begin("browse");
    test_single();
    test_walk();
    test_no_current();
    test_dir_payload();
    return t_summary();
}
