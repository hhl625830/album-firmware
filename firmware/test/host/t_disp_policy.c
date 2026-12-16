/**
 * t_disp_policy.c — 显示策略（快照 → 渲染计划）的纯逻辑断言
 *
 * 这里断的是"没有屏幕也必须确定"的部分：
 *   - 照片该不该画（NONE / LOADING / READY 三态，混一个就是黑屏或旧图冒充新图）
 *   - 文字与场景冲突时谁让步（CACHE_LOW_SPACE 只在 photo 上叠条，不许切场景）
 *   - 断网在配对界面上怎么显示（角标，不许吞掉配对正文）
 *   - 灯关掉之后语义是否仍然完整
 *   - 同一份输入是否永远得到同一份输出（渲染循环每帧都调，不确定性会变成闪屏）
 */
#include "disp_policy.h"

#include "app_pair_text.h"
#include "t.h"

static ui_model_snapshot_t mk_snap(app_scene_id_t scene)
{
    ui_model_snapshot_t s;
    memset(&s, 0, sizeof(s));
    s.scene = scene;
    return s;
}

static app_state_t mk_state(const char *asset)
{
    app_state_t st;
    memset(&st, 0, sizeof(st));
    st.net_up = true;
    st.sd_ok = true;
    if (asset != NULL) {
        snprintf(st.cur_asset_id, sizeof(st.cur_asset_id), "%s", asset);
    }
    return st;
}

static disp_env_t mk_env(void)
{
    /* 指定初始化：env 以后再加字段（页码之类）不会让这里编译失败，
     * 也就不会有人图省事把新字段默认成「恰好通过」的值 */
    const disp_env_t e = { .panel_ready = true, .first_frame = true, .led_enabled = true };
    return e;
}

/** 忽略灯字段的比较：用于验证"关灯不影响任何屏幕语义" */
static int same_except_led(const disp_frame_t *a, const disp_frame_t *b)
{
    return a->main == b->main &&
           a->photo == b->photo &&
           a->badges == b->badges &&
           a->show_title == b->show_title &&
           a->show_text == b->show_text &&
           a->show_progress == b->show_progress &&
           a->progress == b->progress &&
           a->entry_len == b->entry_len &&
           a->show_strip == b->show_strip &&
           a->cand_count == b->cand_count &&
           a->strip_page == b->strip_page &&
           a->keypad_enabled == b->keypad_enabled &&
           a->backlight == b->backlight;
}

int main(void)
{
    t_begin("disp_policy");

    app_state_t wifi_state = mk_state(NULL);
    wifi_state.net_connected_at_us = 1000000;
    t_true(app_wifi_connected_badge_visible(&wifi_state, 1000000),
           "联网后立即显示白色 Wi-Fi 提示");
    t_true(app_wifi_connected_badge_visible(
               &wifi_state, wifi_state.net_connected_at_us +
                                APP_WIFI_CONNECTED_BADGE_VISIBLE_US - 1),
           "联网 10 秒前仍显示白色 Wi-Fi 提示");
    t_true(!app_wifi_connected_badge_visible(
               &wifi_state, wifi_state.net_connected_at_us +
                                APP_WIFI_CONNECTED_BADGE_VISIBLE_US),
           "联网满 10 秒后隐藏白色 Wi-Fi 提示");

    const disp_env_t env = mk_env();
    const app_state_t st_photo = mk_state("7f3a1c2e-0000-4000-8000-000000000001");
    const app_state_t st_empty = mk_state(NULL);

    /* ================= 1. 缺输入时最保守 ================= */
    {
        const disp_frame_t f = disp_policy_resolve(NULL, &st_photo, &env);
        t_eq_int(f.main, DISP_MAIN_BOOT, "null snap → BOOT");
        t_eq_int(f.photo, DISP_PHOTO_NONE, "null snap → 无照片");
        t_true(!f.backlight, "null snap → 不点背光");
        t_true(!f.led.on, "null snap → 灯灭");

        const disp_frame_t g = disp_policy_resolve(&(ui_model_snapshot_t){ .scene = SCENE_PHOTO }, NULL, &env);
        t_eq_int(g.main, DISP_MAIN_BOOT, "null state → BOOT（不敢声称有照片）");
        t_eq_int(g.photo, DISP_PHOTO_NONE, "null state → 无照片");

        /* env 缺失：语义照常解析，只是不点背光 */
        const ui_model_snapshot_t s = mk_snap(SCENE_LISTENING);
        const disp_frame_t h = disp_policy_resolve(&s, &st_photo, NULL);
        t_eq_int(h.main, DISP_MAIN_NOTICE, "null env 仍能解析场景");
        t_true(!h.backlight, "null env → 背光关");
    }

    /* ================= 2. 十个场景的主区域 ================= */
    {
        const struct {
            app_scene_id_t scene;
            disp_main_t    want;
            const char    *name;
        } table[] = {
            { SCENE_BOOT,       DISP_MAIN_BOOT,   "BOOT → 启动动效" },
            { SCENE_IDLE,       DISP_MAIN_IDLE,   "IDLE → 待机" },
            { SCENE_PHOTO,      DISP_MAIN_PHOTO,  "PHOTO → 照片" },
            { SCENE_LISTENING,  DISP_MAIN_NOTICE, "LISTENING → 大字提示" },
            { SCENE_THINKING,   DISP_MAIN_NOTICE, "THINKING → 大字提示" },
            { SCENE_EMPTY,      DISP_MAIN_NOTICE, "EMPTY → 大字提示" },
            { SCENE_NET_CONFIG, DISP_MAIN_NOTICE, "NET_CONFIG → 大字提示" },
            { SCENE_OTA,        DISP_MAIN_OTA,    "OTA → 进度环" },
            { SCENE_FAULT,      DISP_MAIN_NOTICE, "FAULT → 大字提示" },
            { SCENE_PAIR,       DISP_MAIN_PAIR,   "PAIR → 配对键盘" },
        };
        for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
            const ui_model_snapshot_t s = mk_snap(table[i].scene);
            const disp_frame_t f = disp_policy_resolve(&s, &st_photo, &env);
            t_eq_int(f.main, table[i].want, table[i].name);
        }

        /* 越界场景值不许映射到 PAIR/OTA 这类"会接管输入"的布局 */
        const ui_model_snapshot_t bad = mk_snap((app_scene_id_t)200);
        const disp_frame_t fb = disp_policy_resolve(&bad, &st_photo, &env);
        t_eq_int(fb.main, DISP_MAIN_BOOT, "未知场景 → BOOT（不猜）");
    }

    /* ================= 3. 照片三态 ================= */
    {
        const ui_model_snapshot_t ph = mk_snap(SCENE_PHOTO);

        disp_frame_t f = disp_policy_resolve(&ph, &st_photo, &env);
        t_eq_int(f.photo, DISP_PHOTO_READY, "有 asset → READY");

        f = disp_policy_resolve(&ph, &st_empty, &env);
        t_eq_int(f.photo, DISP_PHOTO_LOADING, "场景已切但图未落位 → LOADING");
        t_eq_int(f.main, DISP_MAIN_PHOTO, "LOADING 时布局仍是 PHOTO（不能跳）");

        /* 其余场景下，上一张的 asset 留在运行态也不能画出来 */
        const app_scene_id_t others[] = { SCENE_THINKING, SCENE_LISTENING, SCENE_IDLE,
                                          SCENE_OTA, SCENE_FAULT, SCENE_PAIR, SCENE_EMPTY };
        const char *names[] = { "THINKING 不画旧图", "LISTENING 不画旧图", "IDLE 不画旧图",
                                "OTA 不画旧图", "FAULT 不画旧图", "PAIR 不画旧图", "EMPTY 不画旧图" };
        for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
            const ui_model_snapshot_t s = mk_snap(others[i]);
            t_eq_int(disp_policy_resolve(&s, &st_photo, &env).photo, DISP_PHOTO_NONE, names[i]);
        }

        /* 空串与 NULL 都要当成"没有照片" */
        app_state_t blank = mk_state(NULL);
        t_eq_int(disp_policy_resolve(&ph, &blank, &env).photo, DISP_PHOTO_LOADING, "无 asset → LOADING");
    }

    /* ================= 4. 角标 ================= */
    {
        const ui_model_snapshot_t ph = mk_snap(SCENE_PHOTO);
        app_state_t st = mk_state(NULL);

        /* 断网 = 「先连上过、现在掉了」。只把 net_up 置 false 是「还没连上」（开机
         * 前 1~4 秒就是这个状态），不能画成断网 —— 那样每次开机都闪一个灰 wifi。 */
        st.net_ever_up = true;
        st.net_up = false;
        disp_frame_t f = disp_policy_resolve(&ph, &st, &env);
        t_true((f.badges & DISP_BADGE_NET) != 0, "连过又掉线 → NET 角标");
        t_eq_int(f.main, DISP_MAIN_PHOTO, "断网不切场景（照片照画）");

        st.net_up = true;
        f = disp_policy_resolve(&ph, &st, &env);
        t_true((f.badges & DISP_BADGE_NET) == 0, "联网 → 不再显示灰标（S3 判据不触发）");
        t_true((f.badges & DISP_BADGE_NET_ON) != 0, "联网 → 白色 Wi-Fi 角标常驻（S2）");

        st.muted = true;
        f = disp_policy_resolve(&ph, &st, &env);
        t_true((f.badges & DISP_BADGE_MUTE) != 0, "静音 → MUTE 角标");
        t_true((f.badges & DISP_BADGE_NET) == 0, "联网时不误报灰标 NET");

        st.net_up = false;
        f = disp_policy_resolve(&ph, &st, &env);
        t_eq_int(f.badges, DISP_BADGE_NET | DISP_BADGE_MUTE, "断网 + 静音 → 两个角标");

        /* S4：初始化完成（scene 已离开 BOOT）但从未连上 → 灰标常驻。
         * 注意这不是 S3「连过又掉线」，两条分支刻意分开；A3 的冷启动防线
         * 仍由 S1（BOOT 期不画）保证，见下面的 BOOT 断言。 */
        app_state_t st_cold = mk_state(NULL);
        st_cold.net_up = false;
        st_cold.net_ever_up = false;
        f = disp_policy_resolve(&ph, &st_cold, &env);
        t_true((f.badges & DISP_BADGE_NET) != 0, "非 BOOT 且从未连上 → 灰标（S4）");
        t_true((f.badges & DISP_BADGE_NET_ON) == 0, "S4 不能误点亮白标");

        /* BOOT 期不画：app_state 里 net_up 初值就是 false，照实画会闪一个"断网" */
        const ui_model_snapshot_t boot = mk_snap(SCENE_BOOT);
        st.net_up = false;
        st.muted = true;
        f = disp_policy_resolve(&boot, &st, &env);
        t_eq_int(f.badges, 0, "BOOT 期不画角标（避免开机误报断网）");

        /* 配对界面：页面自带标题，V1.9 起 Wi-Fi 角标隐藏（设计 §2.1 隐藏例外） */
        const ui_model_snapshot_t pair = mk_snap(SCENE_PAIR);
        app_state_t st_pair = mk_state(NULL);
        st_pair.net_ever_up = true;
        st_pair.net_up = false;
        f = disp_policy_resolve(&pair, &st_pair, &env);
        t_eq_int(f.main, DISP_MAIN_PAIR, "断网不顶掉配对布局");
        t_true((f.badges & (DISP_BADGE_NET | DISP_BADGE_NET_ON)) == 0,
               "配对页隐藏 Wi-Fi 角标（页面自带标题）");
    }

    /* ================= 4b. V1.9 T33 角标四态真值表（S1–S4） =================
     *
     * 判据只用既有 app_state 字段，不新增状态。每组断言「Wi-Fi 两位精确等于」，
     * 避免某个分支同时点亮白/灰（那会让渲染层按 if/else 顺序静默选一张）。
     * 隐藏例外（NET_CONFIG / PAIR）也在这里钉死：页面上没有角标，就不该有命中区。
     */
    {
        const unsigned wifi_bits = DISP_BADGE_NET | DISP_BADGE_NET_ON;

        ui_model_snapshot_t s_boot = mk_snap(SCENE_BOOT);
        app_state_t a = mk_state(NULL);
        a.net_up = true;
        a.net_ever_up = true;
        t_eq_int(disp_policy_resolve(&s_boot, &a, &env).badges & wifi_bits, 0,
                 "S1 BOOT（已连过/已连）→ 不画角标");

        a = mk_state(NULL);
        a.net_up = false;
        a.net_ever_up = false;
        t_eq_int(disp_policy_resolve(&s_boot, &a, &env).badges & wifi_bits, 0,
                 "S1 BOOT（从未连上）→ 不画角标，冷启动不闪灰");

        const ui_model_snapshot_t s_photo = mk_snap(SCENE_PHOTO);
        a = mk_state(NULL);
        a.net_up = true;
        a.net_ever_up = false; /* 刚拿到 IP，ever_up 可能还没同步 */
        t_eq_int(disp_policy_resolve(&s_photo, &a, &env).badges & wifi_bits,
                 DISP_BADGE_NET_ON, "S2 已连网（ever_up=false）→ 只白不灰");

        a.net_ever_up = true;
        t_eq_int(disp_policy_resolve(&s_photo, &a, &env).badges & wifi_bits,
                 DISP_BADGE_NET_ON, "S2 已连网（ever_up=true）→ 只白不灰");

        a.net_up = false;
        t_eq_int(disp_policy_resolve(&s_photo, &a, &env).badges & wifi_bits,
                 DISP_BADGE_NET, "S3 连过又掉线 → 只灰不白（原误报防线）");

        a.net_ever_up = false;
        t_eq_int(disp_policy_resolve(&s_photo, &a, &env).badges & wifi_bits,
                 DISP_BADGE_NET, "S4 非 BOOT 且从未连上 → 灰标");

        const ui_model_snapshot_t s_idle = mk_snap(SCENE_IDLE);
        t_eq_int(disp_policy_resolve(&s_idle, &a, &env).badges & wifi_bits,
                 DISP_BADGE_NET, "S4 IDLE 同样显示灰标");

        const ui_model_snapshot_t s_netcfg = mk_snap(SCENE_NET_CONFIG);
        a = mk_state(NULL);
        a.net_up = true;
        a.net_ever_up = true;
        t_eq_int(disp_policy_resolve(&s_netcfg, &a, &env).badges & wifi_bits, 0,
                 "NET_CONFIG 页隐藏角标（页面自带标题）");

        const ui_model_snapshot_t s_pair2 = mk_snap(SCENE_PAIR);
        a.net_up = false;
        a.net_ever_up = true;
        t_eq_int(disp_policy_resolve(&s_pair2, &a, &env).badges & wifi_bits, 0,
                 "PAIR 页隐藏角标（页面自带标题）");
    }

    /* ================= 4c. V1.9 T35：WIFI_* 覆盖页 =================
     * 四个场景都必须落到 DISP_MAIN_WIFI（漏一个就掉进 default 的 BOOT 页）；
     * 覆盖页隐藏角标与 S4 横条（用同一可见性真源），且 photo=NONE。
     */
    {
        const app_scene_id_t wifi[] = { SCENE_WIFI_SCAN, SCENE_WIFI_LIST,
                                        SCENE_WIFI_PASS, SCENE_WIFI_CONNECT };
        app_state_t cold = mk_state(NULL);
        cold.net_up = false;
        cold.net_ever_up = false;

        for (size_t i = 0; i < sizeof(wifi) / sizeof(wifi[0]); i++) {
            ui_model_snapshot_t s = mk_snap(wifi[i]);
            const disp_frame_t f = disp_policy_resolve(&s, &cold, &env);
            t_eq_int((long)f.main, (long)DISP_MAIN_WIFI, "WIFI_* → DISP_MAIN_WIFI");
            t_eq_int((long)f.photo, (long)DISP_PHOTO_NONE, "WIFI_* 不画照片");
            t_eq_int((long)(f.badges & (DISP_BADGE_NET | DISP_BADGE_NET_ON)), 0,
                     "WIFI_* 隐藏 Wi-Fi 角标");
            t_eq_int((long)f.strip_hint, (long)DISP_STRIP_NONE,
                     "WIFI_* 不显示 S4 横条（页面自带标题）");
            t_true(!app_scene_shows_wifi_badge(wifi[i]), "可见性真源：WIFI_* 隐藏");
            /* A8/A13：「再扫一次」按钮只在 SCAN 页可见（列表/密码页同一坐标是行/键） */
            t_true(f.wifi_scan == (wifi[i] == SCENE_WIFI_SCAN),
                   "仅 SCENE_WIFI_SCAN 置 frame.wifi_scan");
        }

        ui_model_snapshot_t s_scan = mk_snap(SCENE_WIFI_SCAN);
        ui_model_snapshot_t s_list = mk_snap(SCENE_WIFI_LIST);
        const disp_frame_t fa = disp_policy_resolve(&s_scan, &cold, &env);
        const disp_frame_t fb = disp_policy_resolve(&s_list, &cold, &env);
        t_true(fa.wifi_scan && !fb.wifi_scan, "SCAN 显示重扫按钮、LIST 不显示");
        t_true(!disp_frame_equal(&fa, &fb), "SCAN 与 LIST 帧不等");
        disp_frame_t fc = fa;
        fc.wifi_scan = false;
        t_true(!disp_frame_equal(&fa, &fc), "wifi_scan 位变化必须被帧比较感知");
    }

    /* ================= 5. 文字透传 ================= */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_FAULT);
        disp_frame_t f = disp_policy_resolve(&s, &st_empty, &env);
        t_true(!f.show_title, "空标题不显示");
        t_true(!f.show_text, "空正文不显示");

        snprintf(s.title, sizeof(s.title), "照片加载失败");
        snprintf(s.text, sizeof(s.text), "请稍后重试");
        f = disp_policy_resolve(&s, &st_empty, &env);
        t_true(f.show_title, "标题透传");
        t_true(f.show_text, "正文透传");

        /* CACHE_LOW_SPACE 只改 text 不改 scene —— 最典型的一处冲突 */
        ui_model_snapshot_t ph = mk_snap(SCENE_PHOTO);
        snprintf(ph.title, sizeof(ph.title), "存储空间不足");
        snprintf(ph.text, sizeof(ph.text), "正在清理旧照片");
        f = disp_policy_resolve(&ph, &st_photo, &env);
        t_eq_int(f.main, DISP_MAIN_PHOTO, "提示不切断照片");
        t_eq_int(f.photo, DISP_PHOTO_READY, "提示不挤掉照片");
        t_true(f.show_title && f.show_text, "照片上的提示条仍要显示");
    }

    /* ================= 6. OTA 进度 ================= */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_OTA);
        s.progress = 42;
        disp_frame_t f = disp_policy_resolve(&s, &st_empty, &env);
        t_true(f.show_progress, "OTA 显示百分比");
        t_eq_int(f.progress, 42, "进度原样");

        s.progress = 250;
        f = disp_policy_resolve(&s, &st_empty, &env);
        t_eq_int(f.progress, 100, "越界进度截到 100");

        /* 非 OTA 场景不许残留进度：否则待机界面上会画出一个 42% 的环 */
        const ui_model_snapshot_t idle = mk_snap(SCENE_IDLE);
        f = disp_policy_resolve(&idle, &st_empty, &env);
        t_true(!f.show_progress, "非 OTA 不显示百分比");
        t_eq_int(f.progress, 0, "非 OTA 进度恒为 0");
    }

    /* ================= 7. 配对位数与码字符 ================= */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_PAIR);
        s.entry_len = 3;
        disp_frame_t f = disp_policy_resolve(&s, &st_empty, &env);
        t_eq_int(f.entry_len, 3, "已输入位数");

        s.entry_len = 9;
        f = disp_policy_resolve(&s, &st_empty, &env);
        t_eq_int(f.entry_len, 6, "只有 6 格，多余的位截断");

        const ui_model_snapshot_t ota = mk_snap(SCENE_OTA);
        f = disp_policy_resolve(&ota, &st_empty, &env);
        t_eq_int(f.entry_len, 0, "非配对场景不残留位数");
    }

    /* ============ 7b. 码字符必须透传到渲染层（否则屏上只有白块，没有数字）============ */
    {
        /* 位数由 app_ui_model 与 pair_flow 各自定义，必须一致 —— 本层不能 include
         * app_net（分层红线），所以对齐这件事只能在这里断言 */
        t_eq_int(UI_MODEL_ENTRY_MAX, 6, "码位数与 PAIR_CODE_LEN 一致（6）");

        ui_model_snapshot_t s = mk_snap(SCENE_PAIR);
        s.entry_len = 3;
        memcpy(s.entry, "482", 3);
        s.entry[3] = '\0';
        disp_frame_t f = disp_policy_resolve(&s, &st_empty, &env);
        t_eq_str(f.entry, "482", "码字符透传：用户能看见自己输的 482");
        t_true(f.entry[3] == '\0', "未输入的位不残留字符");
        t_eq_int(f.entry_len, 3, "位数与字符数一致");

        /* 位数相同、某一位不同（删一位重输）必须产生不同的帧，否则屏上不重绘 */
        s.entry[2] = '9';
        const disp_frame_t g = disp_policy_resolve(&s, &st_empty, &env);
        t_true(!disp_frame_equal(&f, &g), "同位数不同字符 → 帧不等（会重绘）");

        /* 非数字字符一律丢弃：脏载荷不该在格子里画出乱码 */
        memset(s.entry, 0, sizeof(s.entry));
        memcpy(s.entry, "1a3", 3);
        s.entry_len = 3;
        f = disp_policy_resolve(&s, &st_empty, &env);
        t_eq_str(f.entry, "1", "非数字字符被截断，不画乱码");

        /* 非配对场景不残留码字符 */
        const ui_model_snapshot_t idle = mk_snap(SCENE_IDLE);
        f = disp_policy_resolve(&idle, &st_empty, &env);
        t_eq_str(f.entry, "", "非配对场景不残留码字符");
    }

    /* ================= 8. 辅助灯 ================= */
    {
        struct {
            app_scene_id_t scene;
            bool           on;
            int            r, g, b;
            int            period;
            const char    *name;
        } table[] = {
            { SCENE_LISTENING,  true,  0,  64, 48, 900,  "听：青，呼吸 900" },
            { SCENE_THINKING,   true,  0,  24, 72, 1400, "查：蓝，呼吸 1400" },
            { SCENE_FAULT,      true,  80, 0,  0,  0,    "故障：红，常亮" },
            { SCENE_NET_CONFIG, true,  72, 48, 0,  0,    "配网：暖黄，常亮" },
            { SCENE_OTA,        true,  48, 48, 48, 1200, "升级：白，呼吸" },
            { SCENE_PAIR,       true,  40, 40, 40, 0,    "配对：白，常亮" },
            { SCENE_EMPTY,      false, 0,  0,  0,  0,    "没找到：灯灭（屏已说清）" },
            { SCENE_IDLE,       false, 0,  0,  0,  0,    "待机：灯灭" },
            { SCENE_PHOTO,      false, 0,  0,  0,  0,    "照片：灯灭（不干扰画面）" },
            { SCENE_BOOT,       false, 0,  0,  0,  0,    "启动：灯灭" },
        };
        for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
            const ui_model_snapshot_t s = mk_snap(table[i].scene);
            const disp_frame_t f = disp_policy_resolve(&s, &st_photo, &env);
            t_eq_int(f.led.on, table[i].on, table[i].name);
            if (table[i].on) {
                t_eq_int(f.led.r, table[i].r, "灯 R");
                t_eq_int(f.led.g, table[i].g, "灯 G");
                t_eq_int(f.led.b, table[i].b, "灯 B");
                t_eq_int(f.led.period_ms, table[i].period, "灯呼吸周期");
            }
        }

        /* 关灯不许丢任何屏幕语义 */
        disp_env_t led_off_env = mk_env();
        led_off_env.led_enabled = false;
        const app_scene_id_t scenes[] = { SCENE_PAIR, SCENE_OTA, SCENE_LISTENING, SCENE_THINKING,
                                          SCENE_FAULT, SCENE_NET_CONFIG, SCENE_PHOTO };
        for (size_t i = 0; i < sizeof(scenes) / sizeof(scenes[0]); i++) {
            const ui_model_snapshot_t s = mk_snap(scenes[i]);
            const disp_frame_t a = disp_policy_resolve(&s, &st_photo, &env);
            const disp_frame_t b = disp_policy_resolve(&s, &st_photo, &led_off_env);
            t_true(!b.led.on, "关灯后灯灭");
            t_eq_int(b.led.r | b.led.g | b.led.b, 0, "关灯后颜色清零");
            t_true(same_except_led(&a, &b), "关灯不影响主区域/角标/背光语义");
        }
    }

    /* ================= 9. 背光时机 ================= */
    {
        const ui_model_snapshot_t s = mk_snap(SCENE_PHOTO);

        disp_env_t e = mk_env();
        e.panel_ready = false;
        disp_frame_t f = disp_policy_resolve(&s, &st_photo, &e);
        t_true(!f.backlight, "面板未就绪不点背光");
        t_eq_int(f.main, DISP_MAIN_PHOTO, "背光关不影响场景解析");

        e = mk_env();
        e.first_frame = false; /* 首帧还没画完：此时点亮会看到花屏 */
        f = disp_policy_resolve(&s, &st_photo, &e);
        t_true(!f.backlight, "首帧未完成不点背光");

        f = disp_policy_resolve(&s, &st_photo, &env);
        t_true(f.backlight, "面板就绪 + 首帧完成 → 点背光");
    }

    /* ================= 9b. 夜间背光等级与强制关灯 ================= */
    {
        const ui_model_snapshot_t s = mk_snap(SCENE_PHOTO);
        disp_env_t e = mk_env();
        disp_frame_t f = disp_policy_resolve(&s, &st_photo, &e);
        t_eq_int(f.backlight_pct, 100, "默认背光全亮");

        e = mk_env();
        e.night_dim = true;
        f = disp_policy_resolve(&s, &st_photo, &e);
        t_eq_int(f.backlight_pct, 25, "夜间低亮 25%");
        t_true(f.backlight, "低亮仍算背光开启");

        e = mk_env();
        e.screen_off = true;
        f = disp_policy_resolve(&s, &st_photo, &e);
        t_eq_int(f.backlight_pct, 0, "夜间熄屏背光 0%");
        t_true(!f.backlight, "熄屏时布尔背光同步关闭");

        e = mk_env();
        e.screen_off = true;
        e.night_dim = true;
        f = disp_policy_resolve(&s, &st_photo, &e);
        t_eq_int(f.backlight_pct, 0, "熄屏优先于低亮");

        e = mk_env();
        e.first_frame = false;
        e.night_dim = true;
        f = disp_policy_resolve(&s, &st_photo, &e);
        t_eq_int(f.backlight_pct, 0, "首帧未完成强制不点背光");

        const ui_model_snapshot_t ota = mk_snap(SCENE_OTA);
        e = mk_env();
        f = disp_policy_resolve(&ota, &st_photo, &e);
        t_true(f.led.on, "OTA 场景辅助灯默认亮");
        e.led_force_off = true;
        f = disp_policy_resolve(&ota, &st_photo, &e);
        t_true(!f.led.on, "夜间强制关闭辅助灯");
        t_eq_int(f.backlight_pct, 100, "关辅助灯不影响背光");

        const disp_env_t base = mk_env();
        const disp_frame_t a = disp_policy_resolve(&s, &st_photo, &base);
        disp_env_t dim = mk_env();
        dim.night_dim = true;
        const disp_frame_t b = disp_policy_resolve(&s, &st_photo, &dim);
        t_true(!disp_frame_equal(&a, &b), "背光等级变化触发重绘");
    }

    /* ================= 10. 差异比较驱动重绘 ================= */
    {
        const ui_model_snapshot_t s = mk_snap(SCENE_PHOTO);
        const disp_frame_t a = disp_policy_resolve(&s, &st_photo, &env);
        const disp_frame_t b = disp_policy_resolve(&s, &st_photo, &env);
        t_true(disp_frame_equal(&a, &b), "同一输入 → 计划相等（不会每帧重绘）");
        t_true(disp_frame_equal(&a, &a), "同一指针相等");
        t_true(!disp_frame_equal(&a, NULL), "与 NULL 不等");
        t_true(disp_frame_equal(NULL, NULL), "双 NULL 视为相等（不崩）");

        disp_frame_t c = a;
        c.progress = 1;
        t_true(!disp_frame_equal(&a, &c), "进度变 → 不等");
        c = a;
        c.badges |= DISP_BADGE_NET;
        t_true(!disp_frame_equal(&a, &c), "角标变 → 不等");
        c = a;
        c.led.period_ms = 900;
        t_true(!disp_frame_equal(&a, &c), "灯呼吸周期变 → 不等");
        c = a;
        c.photo = DISP_PHOTO_LOADING;
        t_true(!disp_frame_equal(&a, &c), "照片三态变 → 不等");
        c = a;
        c.backlight = !a.backlight;
        t_true(!disp_frame_equal(&a, &c), "背光变 → 不等");
    }

    /* ================= 11. 无副作用 / 决定性 ================= */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_OTA);
        snprintf(s.title, sizeof(s.title), "升级中");
        s.progress = 77;
        app_state_t st = mk_state("a");

        ui_model_snapshot_t s0 = s;
        app_state_t st0 = st;
        disp_env_t e0 = env;

        const disp_frame_t first = disp_policy_resolve(&s, &st, &env);
        for (int i = 0; i < 100; i++) {
            const disp_frame_t again = disp_policy_resolve(&s, &st, &env);
            if (!disp_frame_equal(&first, &again)) {
                t_true(0, "重复解析必须完全一致");
                break;
            }
        }
        t_true(1, "重复解析一致");
        t_true(memcmp(&s, &s0, sizeof(s)) == 0, "解析不修改快照");
        t_true(memcmp(&st, &st0, sizeof(st)) == 0, "解析不修改运行态");
        t_true(memcmp(&env, &e0, sizeof(env)) == 0, "解析不修改环境");
    }

    /* ================= 12. 候选条：照片画面 + 选择态 + 多张，三个条件缺一不可 =================
     *
     * mk_env 故意不设 cand_selecting（保持默认 false）：条子出不出现必须由每一条断言
     * 显式表达，不能靠构造函数的默认值"恰好通过"。
     */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_PHOTO);
        disp_env_t e_sel = env;
        e_sel.cand_selecting = true;

        s.cand_count = 0;
        disp_frame_t f = disp_policy_resolve(&s, &st_photo, &e_sel);
        t_true(!f.show_strip, "无候选不画条");

        s.cand_count = 1;
        f = disp_policy_resolve(&s, &st_photo, &e_sel);
        t_true(!f.show_strip, "单张不画条（直接铺满）");

        s.cand_count = 5;
        f = disp_policy_resolve(&s, &st_photo, &e_sel);
        t_true(f.show_strip, "选择态 + 多张 → 画条");
        t_eq_int(f.cand_count, 5, "张数透传给渲染层");

        /* 表里还有 5 张，但用户此刻在看照片：条子必须退场。
         * 缺这一条判据的后果是「搜过一次之后这台相框就再也不是相框」——
         * 点选不退、无人再搜就永远遮着底部 1/5，而且没有退出路径。 */
        s.cand_count = 5;
        f = disp_policy_resolve(&s, &st_photo, &env); /* env 的 cand_selecting = false */
        t_true(!f.show_strip, "观看态不画条（表里还有候选，但用户在看照片）");
        t_eq_int(f.cand_count, 0, "不画条时张数必须为 0");

        s.cand_count = 9;
        f = disp_policy_resolve(&s, &st_photo, &e_sel);
        t_eq_int(f.cand_count, 9, "上限 9 张照传");

        /* 还没到照片画面时不许提前画条：那是一排点不动的格子 */
        const app_scene_id_t others[] = { SCENE_THINKING, SCENE_EMPTY, SCENE_LISTENING,
                                          SCENE_OTA, SCENE_PAIR, SCENE_IDLE, SCENE_FAULT };
        const char *names[] = { "THINKING 不画条", "EMPTY 不画条", "LISTENING 不画条",
                                "OTA 不画条", "PAIR 不画条", "IDLE 不画条", "FAULT 不画条" };
        for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
            ui_model_snapshot_t o = mk_snap(others[i]);
            o.cand_count = 5;
            const disp_frame_t fo = disp_policy_resolve(&o, &st_photo, &e_sel);
            t_true(!fo.show_strip, names[i]);
            t_eq_int(fo.cand_count, 0, "不画条时张数必须为 0（否则渲染层按脏值算布局）");
        }

        /* 照片还没落位时条子照样画：用户可以先挑，不必等第一张解码完 */
        s.cand_count = 5;
        f = disp_policy_resolve(&s, &st_empty, &e_sel);
        t_eq_int(f.photo, DISP_PHOTO_LOADING, "LOADING 状态");
        t_true(f.show_strip, "LOADING 时也画条（先挑后看）");
    }

    /* ============ 12b. 页码必须进帧，否则翻页时判定"无变化"不重绘 ============ */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_PHOTO);
        s.cand_count = 9; /* 2 页 */

        disp_env_t e = env;
        e.cand_selecting = true;
        e.cand_page = 0;
        const disp_frame_t p0 = disp_policy_resolve(&s, &st_photo, &e);
        t_eq_int(p0.strip_page, 0, "第 1 页");

        e.cand_page = 1;
        const disp_frame_t p1 = disp_policy_resolve(&s, &st_photo, &e);
        t_eq_int(p1.strip_page, 1, "第 2 页");
        t_true(!disp_frame_equal(&p0, &p1), "翻页必须让帧判定为变化（否则屏上还是第一页）");

        /* 候选被截短后旧页码越界：页码由本层 clamp，不能把越界值丢给渲染层 */
        e.cand_page = 9;
        const disp_frame_t pc = disp_policy_resolve(&s, &st_photo, &e);
        t_eq_int(pc.strip_page, 1, "越界页码 clamp 到最后一页");

        ui_model_snapshot_t s3 = mk_snap(SCENE_PHOTO);
        s3.cand_count = 3; /* 只有 1 页 */
        e.cand_page = 1;
        const disp_frame_t p3 = disp_policy_resolve(&s3, &st_photo, &e);
        t_eq_int(p3.strip_page, 0, "只有一页时页码恒 0");

        /* 不画条时页码必须清零，防止渲染层按上个场景的脏页码画 */
        ui_model_snapshot_t gone = mk_snap(SCENE_THINKING);
        gone.cand_count = 9;
        const disp_frame_t pg = disp_policy_resolve(&gone, &st_photo, &e);
        t_true(!pg.show_strip, "非照片场景不画条");
        t_eq_int(pg.strip_page, 0, "不画条时页码为 0");

        /* env 传 NULL 不崩、按第 0 页处理 */
        const disp_frame_t pn = disp_policy_resolve(&s, &st_photo, NULL);
        t_eq_int(pn.strip_page, 0, "env 为 NULL 时页码取 0");
    }

    /* ============ 12c. 配对键盘：什么时候该置灰 ============ */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_PAIR);

        s.pair_state = (uint8_t)APP_PAIR_ST_IDLE;
        t_true(disp_policy_resolve(&s, &st_photo, &env).keypad_enabled, "未输入时可按键");

        s.pair_state = (uint8_t)APP_PAIR_ST_TYPING;
        t_true(disp_policy_resolve(&s, &st_photo, &env).keypad_enabled, "输入中可按键");

        s.pair_state = (uint8_t)APP_PAIR_ST_READY;
        t_true(disp_policy_resolve(&s, &st_photo, &env).keypad_enabled, "输满那一瞬仍可改（还没发）");

        /* 在途：pair_flow 会拒绝一切按键，界面必须说出来 */
        s.pair_state = (uint8_t)APP_PAIR_ST_CLAIMING;
        t_true(!disp_policy_resolve(&s, &st_photo, &env).keypad_enabled,
               "请求在途时置灰（否则按了没反应像触屏坏了）");

        s.pair_state = (uint8_t)APP_PAIR_ST_LOCKED;
        t_true(!disp_policy_resolve(&s, &st_photo, &env).keypad_enabled, "猜码冷却时置灰");

        s.pair_state = (uint8_t)APP_PAIR_ST_BOUND;
        t_true(!disp_policy_resolve(&s, &st_photo, &env).keypad_enabled, "已绑定不再接受输入");

        /* 非配对场景：键盘不存在，一律 false（防止渲染层按脏值把键盘画出来） */
        ui_model_snapshot_t photo = mk_snap(SCENE_PHOTO);
        photo.pair_state = (uint8_t)APP_PAIR_ST_TYPING;
        t_true(!disp_policy_resolve(&photo, &st_photo, &env).keypad_enabled,
               "非配对场景不画键盘");

        /* 置灰状态变化必须触发重绘 */
        ui_model_snapshot_t a1 = mk_snap(SCENE_PAIR);
        a1.pair_state = (uint8_t)APP_PAIR_ST_CLAIMING;
        ui_model_snapshot_t a2 = mk_snap(SCENE_PAIR);
        a2.pair_state = (uint8_t)APP_PAIR_ST_TYPING;
        const disp_frame_t f1 = disp_policy_resolve(&a1, &st_photo, &env);
        const disp_frame_t f2 = disp_policy_resolve(&a2, &st_photo, &env);
        t_true(!disp_frame_equal(&f1, &f2), "键盘可用性变化要让帧判定为变化");
    }

    /* ================= 13. 正文主权：谁的话不许被横幅顶掉 ================= */
    {
        /*
         * ui_model 的 set_text 原来无条件覆盖，于是配对界面会变成
         * 「6 个格子 + 正在重连」，用户不知道还能不能输码。规则落在 app_core，
         * 让 ui_model（写）和 display（读）用同一套判断。
         */
        t_true(app_scene_owns_text(SCENE_PAIR), "PAIR 独占正文");
        t_true(app_scene_owns_text(SCENE_OTA), "OTA 独占正文");
        t_true(!app_scene_owns_text(SCENE_FAULT), "FAULT 不独占（故障正需要断网原因覆盖泛化文案）");
        t_true(!app_scene_owns_text(SCENE_NET_CONFIG), "NET_CONFIG 不独占（本来就没网）");
        t_true(!app_scene_owns_text(SCENE_PHOTO), "PHOTO 不独占（空间不足提示要能显示）");
        t_true(!app_scene_owns_text(SCENE_LISTENING), "LISTENING 不独占");
        t_true(!app_scene_owns_text(SCENE_THINKING), "THINKING 不独占");
        t_true(!app_scene_owns_text(SCENE_EMPTY), "EMPTY 不独占");
        t_true(!app_scene_owns_text(SCENE_IDLE), "IDLE 不独占");
        t_true(!app_scene_owns_text(SCENE_BOOT), "BOOT 不独占");
    }

    /* ================= 14. v1.1 的 4 个新场景必须落到 NOTICE =================
     *
     * 漏一个就落到 main_of() 的 default → DISP_MAIN_BOOT：用户说完话之后屏上
     * 重画启动页，看起来像设备重启了。这是**最难从代码里看出来**的一类错：
     * 每个 case 都写了，只是少写了一个场景名。
     */
    {
        const app_scene_id_t vo[] = { SCENE_VOICE_RECORDING, SCENE_ERR_ASR, SCENE_ERR_NET,
                                      SCENE_OFFLINE };
        const char *names[] = { "RECORDING", "ERR_ASR", "ERR_NET", "OFFLINE" };
        for (size_t i = 0; i < sizeof(vo) / sizeof(vo[0]); i++) {
            ui_model_snapshot_t s = mk_snap(vo[i]);
            snprintf(s.title, sizeof(s.title), "T");
            const disp_frame_t f = disp_policy_resolve(&s, &st_photo, &env);
            char nm[64];
            snprintf(nm, sizeof(nm), "SCENE_%s → DISP_MAIN_NOTICE（不是 BOOT）", names[i]);
            t_eq_int((long)f.main, (long)DISP_MAIN_NOTICE, nm);
            /* 提示页不该有照片：留着上一张会让用户以为新结果就是那张旧图 */
            t_eq_int((long)f.photo, (long)DISP_PHOTO_NONE, "提示页不带照片");
        }
    }

    /* ================= 15. 顶部常驻横条的推导（优先级：故障 > 静音 > 无） ===== */
    {
        /* 静音：这是用户当前困惑的直接原因 —— 未绑定设备默认静音，
         * 而屏上原本一句解释都没有 */
        app_state_t muted = mk_state(NULL);
        muted.muted = true;
        ui_model_snapshot_t s = mk_snap(SCENE_PAIR);
        t_eq_int((long)disp_policy_resolve(&s, &muted, &env).strip_hint, (long)DISP_STRIP_MUTE,
                 "静音 → DISP_STRIP_MUTE");

        /* 未绑定的设备实际状态：PAIR 场景 + muted。两者必须同时成立才有人能解释
         * 「为什么喊它没反应」—— 这就是那条横条存在的原因 */
        t_true(disp_policy_resolve(&s, &muted, &env).strip_hint != DISP_STRIP_NONE,
               "配对页上也能看到「麦克风已关闭」");

        /* 故障优先：静音用户能自己点开，故障不能 —— 用户改不动的事要先说 */
        app_state_t both = mk_state(NULL);
        both.muted = true;
        both.mic_fault = true;
        t_eq_int((long)disp_policy_resolve(&s, &both, &env).strip_hint,
                 (long)DISP_STRIP_MIC_FAULT, "故障优先于静音");

        app_state_t fault = mk_state(NULL);
        fault.mic_fault = true;
        t_eq_int((long)disp_policy_resolve(&s, &fault, &env).strip_hint,
                 (long)DISP_STRIP_MIC_FAULT, "只有故障 → DISP_STRIP_MIC_FAULT");

        /* 都没有：不许画横条（否则常驻一条空条子，用户以为界面坏了） */
        t_eq_int((long)disp_policy_resolve(&s, &st_photo, &env).strip_hint,
                 (long)DISP_STRIP_NONE, "正常状态无横条");

        /* 照片场景上也要有：关了麦看照片时，用户必须知道喊它不会应 */
        ui_model_snapshot_t ph = mk_snap(SCENE_PHOTO);
        t_eq_int((long)disp_policy_resolve(&ph, &muted, &env).strip_hint,
                 (long)DISP_STRIP_MUTE, "照片场景上静音横条照样显示");

        /* BOOT 期不推导：此时 muted 还是初值，照实画就是开机闪一条"已关闭" */
        ui_model_snapshot_t boot = mk_snap(SCENE_BOOT);
        t_eq_int((long)disp_policy_resolve(&boot, &muted, &env).strip_hint,
                 (long)DISP_STRIP_NONE, "BOOT 期不画横条（避免误报）");

        /* 静音时角标也要亮（角标是"点它有用"，横条是"一句话说明"，两者要同时在） */
        t_true((disp_policy_resolve(&ph, &muted, &env).badges & DISP_BADGE_MUTE) != 0,
               "静音时角标同时点亮");
    }

    /* ================= 15b. V1.9 T34b（A4）：S4 横条 =================
     *
     * 判据（§2.4 签字口径）：非 BOOT、从未连上、无更高优先级横条时出现；
     * S3（连过又掉线）不得出现这句；BOOT/配网/配对/二维码等隐藏页不出现。
     */
    {
        ui_model_snapshot_t ph = mk_snap(SCENE_PHOTO);
        app_state_t s4 = mk_state(NULL);
        s4.net_up = false;
        s4.net_ever_up = false;

        t_eq_int((long)disp_policy_resolve(&ph, &s4, &env).strip_hint,
                 (long)DISP_STRIP_WIFI_NOT_CONNECTED,
                 "S4：非 BOOT 且从未连上 → 『还没连上 Wi-Fi』横条");

        app_state_t s3 = s4;
        s3.net_ever_up = true;
        t_eq_int((long)disp_policy_resolve(&ph, &s3, &env).strip_hint,
                 (long)DISP_STRIP_NONE, "S3：连过又掉线 → 不出『还没连上』（那是假话）");

        app_state_t s4_muted = s4;
        s4_muted.muted = true;
        t_eq_int((long)disp_policy_resolve(&ph, &s4_muted, &env).strip_hint,
                 (long)DISP_STRIP_MUTE, "S4 + 静音 → 让位 MUTE（最低优先级）");

        ui_model_snapshot_t boot = mk_snap(SCENE_BOOT);
        t_eq_int((long)disp_policy_resolve(&boot, &s4, &env).strip_hint,
                 (long)DISP_STRIP_NONE, "BOOT 不显示 S4 横条");

        const app_scene_id_t hidden[] = { SCENE_NET_CONFIG, SCENE_PAIR, SCENE_BIND_QR };
        for (size_t i = 0; i < sizeof(hidden) / sizeof(hidden[0]); i++) {
            ui_model_snapshot_t hs = mk_snap(hidden[i]);
            t_eq_int((long)disp_policy_resolve(&hs, &s4, &env).strip_hint,
                     (long)DISP_STRIP_NONE, "隐藏页不显示 S4 横条");
        }
    }

    /* ================= 16. strip_hint 必须进帧比较 =================
     *
     * 不进帧的表现：用户点角标切静音后，scene / cand_count 都没变，
     * 帧比较判定"无变化"，横条**永远不出现 / 永远不消失** ——
     * 而屏上唯一能解释"为什么喊它没反应"的就是这条横条。
     */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_PHOTO);
        app_state_t off = mk_state("6c1e4f2a-1b3c-4d5e-8f90-a1b2c3d4e5f6");
        app_state_t on  = off;
        on.muted        = true;

        const disp_frame_t f_off = disp_policy_resolve(&s, &off, &env);
        const disp_frame_t f_on  = disp_policy_resolve(&s, &on, &env);

        t_eq_int((long)f_off.strip_hint, (long)DISP_STRIP_NONE, "未静音：无横条");
        t_eq_int((long)f_on.strip_hint, (long)DISP_STRIP_MUTE, "静音：有横条");
        t_true(!disp_frame_equal(&f_off, &f_on), "仅横条变化也判为帧变了（否则永远不重绘）");

        /* 反过来：两份完全一样的帧必须相等，否则每帧全屏重绘（30fps 白烧 PSRAM 带宽） */
        const disp_frame_t f_off2 = disp_policy_resolve(&s, &off, &env);
        t_true(disp_frame_equal(&f_off, &f_off2), "同输入同输出 → 帧相等");

        /* 故障横条与静音横条互换也必须判为变化（文案不同，但两者都不是 NONE） */
        app_state_t flt = off;
        flt.mic_fault   = true;
        const disp_frame_t f_flt = disp_policy_resolve(&s, &flt, &env);
        t_true(!disp_frame_equal(&f_on, &f_flt), "静音横条 ↔ 故障横条要重绘");

        /* 强制只改这一个字段：确认比较里确实有它（而不是被别的字段顺带比出来） */
        disp_frame_t a = f_off;
        disp_frame_t b = f_off;
        b.strip_hint   = DISP_STRIP_MUTE;
        t_true(!disp_frame_equal(&a, &b), "只改 strip_hint 也判为不同");
    }

    /* ================= 17. 降级角标：只在真有照片时点亮 ================= */
    {
        ui_model_snapshot_t s = mk_snap(SCENE_PHOTO);
        s.degraded = true;
        app_state_t st = mk_state("6c1e4f2a-1b3c-4d5e-8f90-a1b2c3d4e5f6");

        const disp_frame_t f = disp_policy_resolve(&s, &st, &env);
        t_eq_int((long)f.main, (long)DISP_MAIN_PHOTO, "降级不进空场景（PRD §5 L4）");
        t_true((f.badges & DISP_BADGE_DEGRADED) != 0, "照片上有降级角标");

        /* 还没画出照片时点角标没有任何指代对象 —— 那是没有意义的标签 */
        s.degraded = true;
        ui_model_snapshot_t th = mk_snap(SCENE_THINKING);
        th.degraded = true;
        t_true((disp_policy_resolve(&th, &st, &env).badges & DISP_BADGE_DEGRADED) == 0,
               "THINKING 页不点亮降级角标（没有结果可标）");

        /* 不降级就不点亮 */
        ui_model_snapshot_t ok = mk_snap(SCENE_PHOTO);
        t_true((disp_policy_resolve(&ok, &st, &env).badges & DISP_BADGE_DEGRADED) == 0,
               "正常结果不点亮降级角标");

        /* 降级位变化必须触发重绘 */
        const disp_frame_t f2 = disp_policy_resolve(&ok, &st, &env);
        t_true(!disp_frame_equal(&f, &f2), "降级位变化要让帧判定为变化");
    }

    return t_summary();
}
