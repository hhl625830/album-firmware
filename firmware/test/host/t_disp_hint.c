/**
 * t_disp_hint.c — A04 新照提示「不切场景 / 不覆盖正文」host 断言
 *
 * 提示必须只落在 badges 位上：任何改 main / title / text 的实现都会在有新照到达
 * 时把用户正在看的配对页或候选条顶掉，而这件事在真机上表现为「莫名其妙跳页」。
 */
#include "t.h"

#include <string.h>

#include "disp_policy.h"

static ui_model_snapshot_t snap_photo(void)
{
    ui_model_snapshot_t s;
    memset(&s, 0, sizeof(s));
    s.scene = SCENE_PHOTO;
    snprintf(s.title, sizeof(s.title), "标题");
    snprintf(s.text, sizeof(s.text), "正文不能被动");
    snprintf(s.asset_id, sizeof(s.asset_id), "11111111-1111-4111-8111-111111111111");
    return s;
}

static app_state_t state_photo(void)
{
    app_state_t st;
    memset(&st, 0, sizeof(st));
    st.scene = (uint8_t)SCENE_PHOTO;
    st.net_up = true;
    st.net_ever_up = true;
    snprintf(st.cur_asset_id, sizeof(st.cur_asset_id), "%s",
             "11111111-1111-4111-8111-111111111111");
    return st;
}

static disp_env_t env_base(void)
{
    disp_env_t e;
    memset(&e, 0, sizeof(e));
    e.panel_ready = true;
    e.first_frame = true;
    e.led_enabled = true;
    return e;
}

int main(void)
{
    const ui_model_snapshot_t s = snap_photo();
    const app_state_t st = state_photo();
    disp_env_t e;
    disp_frame_t base, hinted, quiet;
    bool keep = true;

    t_begin("disp_hint 新照提示");

    /* --- 提示计划三分支 --- */
    t_eq_int(disp_hint_plan(false, false, &keep), DISP_HINT_BADGE, "常态：出角标");
    t_true(!keep, "常态：提示被消费");
    t_eq_int(disp_hint_plan(true, false, &keep), DISP_HINT_BADGE, "操作中：仍出角标");
    t_true(keep, "操作中：提示留缓存");
    t_eq_int(disp_hint_plan(false, true, &keep), DISP_HINT_SILENT, "免打扰：静默");
    t_true(keep, "免打扰：提示留缓存");
    t_eq_int(disp_hint_plan(true, true, &keep), DISP_HINT_BADGE, "操作中优先于免打扰");

    /* --- 提示不切场景、不覆盖正文 --- */
    e = env_base();
    base = disp_policy_resolve(&s, &st, &e);
    e.new_photo_hint = true;
    hinted = disp_policy_resolve(&s, &st, &e);
    t_eq_int(hinted.main, base.main, "main 不变");
    t_eq_int(hinted.photo, base.photo, "photo 三态不变");
    t_eq_int(hinted.show_title, base.show_title, "show_title 不变");
    t_eq_int(hinted.show_text, base.show_text, "show_text 不变");
    t_eq_int(hinted.show_strip, base.show_strip, "候选条不变");
    t_eq_int(hinted.cand_count, base.cand_count, "候选数不变");
    t_true((hinted.badges & DISP_BADGE_NEW_PHOTO) != 0, "只多一个 NEW_PHOTO 角标");
    t_true((hinted.badges & ~(uint8_t)DISP_BADGE_NEW_PHOTO) ==
           (base.badges & ~(uint8_t)DISP_BADGE_NEW_PHOTO), "其余角标不受影响");
    t_true(!disp_frame_equal(&base, &hinted), "角标变化仍需触发重绘");

    /* --- 免打扰：连角标都不出，但正文与照片照旧 --- */
    e = env_base();
    e.new_photo_hint = true;
    e.hint_quiet = true;
    quiet = disp_policy_resolve(&s, &st, &e);
    t_true((quiet.badges & DISP_BADGE_NEW_PHOTO) == 0, "免打扰不出角标");
    t_eq_int(quiet.main, base.main, "免打扰不切场景");
    t_eq_int(quiet.photo, base.photo, "免打扰不丢照片");

    /* --- 配对页独占：提示不能把配对正文顶掉 --- */
    {
        ui_model_snapshot_t pair = snap_photo();
        app_state_t pst = state_photo();
        pair.scene = SCENE_PAIR;
        pst.scene = (uint8_t)SCENE_PAIR;
        snprintf(pair.text, sizeof(pair.text), "请输入 6 位配对码");
        e = env_base();
        e.new_photo_hint = true;
        e.hint_busy = true;
        const disp_frame_t pf = disp_policy_resolve(&pair, &pst, &e);
        t_eq_int(pf.main, DISP_MAIN_PAIR, "配对页未被提示顶掉");
        t_true((pf.badges & DISP_BADGE_NEW_PHOTO) != 0, "配对中提示只进角标");
        t_eq_int(pf.entry_len, pair.entry_len, "码位不变");
    }

    /* --- A09 竖屏配对回退：尺寸不匹配/缺一张 → 不拼版；匹配 → 零缩放左右拼 --- */
    {
        disp_pair_layout_t ok = disp_pair_layout(800U, 480U, 400U, 480U, 400U, 480U);
        t_true(ok.pair, "两张 400x480 拼成 800x480");
        t_eq_int(ok.x0, 0, "左图 x=0");
        t_eq_int(ok.x1, 400, "右图 x=400");
        t_eq_int(ok.w, 400, "原宽不被缩放");
        disp_pair_layout_t no = disp_pair_layout(800U, 480U, 800U, 480U, 800U, 480U);
        t_true(!no.pair, "两张全尺寸放不下 → 回退单张完整适配");
        no = disp_pair_layout(800U, 480U, 0U, 0U, 400U, 480U);
        t_true(!no.pair, "解码失败（0 尺寸）→ 回退单张");
        no = disp_pair_layout(800U, 480U, 400U, 480U, 300U, 480U);
        t_true(!no.pair, "尺寸不同档 → 回退单张");
    }

    return t_summary();
}
