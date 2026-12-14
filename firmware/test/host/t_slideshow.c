/**
 * t_slideshow.c — 低频节拍 / 手动抢占 / 免打扰三分支的 host 断言
 *
 * 策略是纯函数：不读时钟、不碰屏。这里的每条时间线都是注入 now_ms 得出的，
 * 所以「按了之后又被自动换图覆盖」这类只在真机上偶发的错误在这里必现。
 */
#include "t.h"

#include "app_state.h" /* V1.9 T35：WIFI_* 的 watching 判据 */
#include "slideshow.h"

int main(void)
{
    slideshow_t s;

    t_begin("slideshow 轮播策略");

    /* G07：骨架常量存在、可编译、注释标注待标定；这里只断言它是非零有效值 */
    t_true(SLIDESHOW_INTERVAL_MS > 0U, "骨架轮播间隔非零（真机标定后写回）");
    t_eq_int(slideshow_effective_interval(0U), SLIDESHOW_INTERVAL_MS, "0 → 骨架常量");
    t_eq_int(slideshow_effective_interval(1U), SLIDESHOW_MIN_MS, "过小 → 夹紧下限");
    t_eq_int(slideshow_effective_interval(999999999U), SLIDESHOW_MAX_MS, "过大 → 夹紧上限");
    t_eq_int(slideshow_effective_interval(12345U), 12345U, "区间内原样透传");

    /* --- 低频节拍 --- */
    slideshow_init(&s, 1000U);
    t_eq_int(slideshow_update(&s, 100U, false, false, false), SLIDESHOW_WAIT, "首拍只起算不换图");
    t_eq_int(slideshow_update(&s, 1099U, false, false, false), SLIDESHOW_WAIT, "未到间隔不换图");
    t_eq_int(slideshow_update(&s, 1100U, false, false, false), SLIDESHOW_ADVANCE, "到点换图");
    t_eq_int(slideshow_update(&s, 2099U, false, false, false), SLIDESHOW_WAIT, "换图后重新计时");
    t_eq_int(slideshow_update(&s, 2100U, false, false, false), SLIDESHOW_ADVANCE, "第二个节拍");

    /* --- 手动抢占：点选/翻页/配对 --- */
    slideshow_init(&s, 1000U);
    (void)slideshow_update(&s, 0U, false, false, false);
    t_eq_int(slideshow_update(&s, 500U, true, false, false), SLIDESHOW_HOLD_MANUAL,
             "手动操作立即抢占");
    t_eq_int(slideshow_update(&s, 1000U, false, false, false), SLIDESHOW_WAIT,
             "手动后旧节拍作废，不会覆盖用户刚选的图");
    t_eq_int(slideshow_update(&s, 1499U, false, false, false), SLIDESHOW_WAIT, "新节拍仍未到");
    t_eq_int(slideshow_update(&s, 1500U, false, false, false), SLIDESHOW_ADVANCE, "手动后 1000ms 才换");

    /* --- 免打扰三分支 --- */
    slideshow_init(&s, 1000U);
    (void)slideshow_update(&s, 0U, false, false, false);
    t_eq_int(slideshow_update(&s, 1000U, false, true, false), SLIDESHOW_HOLD_QUIET,
             "免打扰：静默不换图");
    t_eq_int(slideshow_update(&s, 5000U, false, true, false), SLIDESHOW_HOLD_QUIET,
             "免打扰持续：仍不换图");
    /* 退出免打扰后重新开始计时，不补一张 */
    t_eq_int(slideshow_update(&s, 5001U, false, false, false), SLIDESHOW_WAIT,
             "退出免打扰不立刻补换图");
    t_eq_int(slideshow_update(&s, 6001U, false, false, false), SLIDESHOW_ADVANCE,
             "退出后按新节拍恢复");

    /* --- 用户操作中：不覆盖正文 --- */
    slideshow_init(&s, 1000U);
    (void)slideshow_update(&s, 0U, false, false, false);
    t_eq_int(slideshow_update(&s, 700U, false, false, true), SLIDESHOW_HOLD_BUSY,
             "配对/OTA 中：不换图");
    t_eq_int(slideshow_update(&s, 1500U, false, false, false), SLIDESHOW_WAIT,
             "结束后重新计时");

    /* --- 优先级：手动 > 操作中 > 免打扰 --- */
    slideshow_init(&s, 1000U);
    t_eq_int(slideshow_update(&s, 0U, true, true, true), SLIDESHOW_HOLD_MANUAL,
             "同时成立时手动优先");
    t_eq_int(slideshow_update(&s, 1000U, false, true, true), SLIDESHOW_HOLD_BUSY,
             "busy 优先于 quiet（操作中角标仍可出，见 disp_hint）");

    /* --- 倒计时自检 --- */
    slideshow_init(&s, 1000U);
    (void)slideshow_update(&s, 100U, false, false, false);
    t_eq_int(slideshow_ms_to_next(&s, 600U), 500U, "剩余 500ms");
    t_eq_int(slideshow_ms_to_next(&s, 1100U), 0U, "到点剩余 0");

    /* --- V1.9 T35 / Q5：配网覆盖页仍算 watching，不得进 HOLD_BUSY ---------
     *
     * 场景→watching 的表在 app_state.h（单一真源）；这里同时验证：
     *  ① 四个 WIFI_* 都被判为「在看照片」；
     *  ② 由此 busy=false，slideshow_update 不会返回 HOLD_BUSY（节拍不被冻结）。
     */
    {
        const app_scene_id_t wifi[] = { SCENE_WIFI_SCAN, SCENE_WIFI_LIST,
                                        SCENE_WIFI_PASS, SCENE_WIFI_CONNECT };
        for (size_t i = 0; i < sizeof(wifi) / sizeof(wifi[0]); i++) {
            t_true(app_scene_watches_photo(wifi[i]), "WIFI_* 仍算 watching（Q5）");
            slideshow_init(&s, 1000U);
            (void)slideshow_update(&s, 0U, false, false, false);
            t_true(slideshow_update(&s, 1000U, false, false, false) != SLIDESHOW_HOLD_BUSY,
                   "WIFI_* 下 busy=false，不进 HOLD_BUSY");
        }
        t_true(app_scene_watches_photo(SCENE_PHOTO), "PHOTO watching");
        t_true(!app_scene_watches_photo(SCENE_PAIR), "PAIR 不是 watching");
        t_true(app_scene_is_wifi_overlay(SCENE_WIFI_LIST), "WIFI_LIST 是覆盖页");
        t_true(!app_scene_is_wifi_overlay(SCENE_PHOTO), "PHOTO 不是覆盖页");
    }

    return t_summary();
}
