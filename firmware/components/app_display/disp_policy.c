/**
 * disp_policy.c — 快照到渲染计划的仲裁实现
 *
 * 全部是纯函数：不读时钟、不写全局、不分配、不碰 LVGL。
 * 屏幕在没有面板的机器上也能被"预演"，这是这个文件存在的唯一理由。
 */
#include "disp_policy.h"

#include <string.h>

#include "app_pair_text.h"
#include "cand_layout.h"

/* 灯色表：亮度刻意压到 255 的 1/4~1/3。
 * WS2812 单灯满亮约 60mA，拍照面框上贴着屏，全亮会在屏边缘反光。
 * 颜色只做辅助：任何一条都必须在 led.on == false 时不影响主区域语义。 */
static const disp_led_t LED_OFF = { false, 0, 0, 0, 0 };

/* 背光等级：与 night_policy 的输出对齐，但本文件不依赖电源组件，保持纯函数。 */
#define DISP_BACKLIGHT_OFF 0U
#define DISP_BACKLIGHT_DIM 25U
#define DISP_BACKLIGHT_FULL 100U

static disp_led_t led_of(app_scene_id_t scene, disp_main_t main)
{
    if (main == DISP_MAIN_OTA) {
        const disp_led_t l = { true, 48, 48, 48, 1200 }; /* 白，慢呼吸 */
        return l;
    }
    if (main == DISP_MAIN_PAIR) {
        const disp_led_t l = { true, 40, 40, 40, 0 }; /* 白，常亮：请用户动手 */
        return l;
    }
    if (main == DISP_MAIN_CONFIRM) {
        /* 暖橙常亮：与配网同一档色。红色会读成"设备坏了"，
         * 而这里只是一次需要用户想清楚的操作 */
        const disp_led_t l = { true, 72, 48, 0, 0 };
        return l;
    }
    if (main != DISP_MAIN_NOTICE) {
        return LED_OFF; /* BOOT / IDLE / PHOTO：屏自己会说话，灯是干扰 */
    }

    switch (scene) {
    case SCENE_LISTENING:
    case SCENE_VOICE_RECORDING: {
        /* 录音中与「已唤醒待起音」共用同一档绿灯呼吸：对用户来说这两步是同一件事
         * （它在听），差别只在副行文案。灯不该替屏幕表达更细的语义 */
        const disp_led_t l = { true, 0, 64, 48, 900 };
        return l;
    }
    case SCENE_THINKING: {
        const disp_led_t l = { true, 0, 24, 72, 1400 };
        return l;
    }
    case SCENE_NET_CONFIG: {
        const disp_led_t l = { true, 72, 48, 0, 0 };
        return l;
    }
    case SCENE_FAULT: {
        const disp_led_t l = { true, 80, 0, 0, 0 };
        return l;
    }
    default:
        /* EMPTY：屏上已经是大字「没有找到」，再闪灯只是烦人 */
        return LED_OFF;
    }
}

static disp_main_t main_of(app_scene_id_t scene)
{
    switch (scene) {
    case SCENE_BOOT:       return DISP_MAIN_BOOT;
    case SCENE_IDLE:       return DISP_MAIN_IDLE;
    case SCENE_PHOTO:      return DISP_MAIN_PHOTO;
    case SCENE_OTA:        return DISP_MAIN_OTA;
    case SCENE_PAIR:       return DISP_MAIN_PAIR;
    /* 确认弹窗必须单独一档：它要盖住底下的照片，并且只有两个可点区域 */
    case SCENE_CONFIRM_UNBIND: return DISP_MAIN_CONFIRM;
    case SCENE_BIND_QR:        return DISP_MAIN_BIND_QR;
    /* V1.9 T35：四个 WIFI_* 场景共用覆盖页布局；PASS/CONNECT 本批只占位，
     * 真落到那里也先画搜索/提示层，不会掉进 default 的 BOOT 页。 */
    case SCENE_WIFI_SCAN:
    case SCENE_WIFI_LIST:
    case SCENE_WIFI_PASS:
    case SCENE_WIFI_CONNECT:   return DISP_MAIN_WIFI;
    /* 下面这些共用「大字提示」布局：只有文案不同，布局一致 */
    case SCENE_LISTENING:
    case SCENE_THINKING:
    case SCENE_EMPTY:
    case SCENE_NET_CONFIG:
    case SCENE_FAULT:
    /* v1.1 追加的 4 个语音落点。**必须逐个列出来**：漏一个就落到 default 的
     * DISP_MAIN_BOOT —— 用户说完话之后屏上会重画启动页，看起来像设备重启了。 */
    case SCENE_VOICE_RECORDING:
    case SCENE_ERR_ASR:
    case SCENE_ERR_NET:
    case SCENE_OFFLINE:    return DISP_MAIN_NOTICE;
    default:               return DISP_MAIN_BOOT;
    }
}

/**
 * 顶部常驻横条推导。**优先级：故障 > 静音 > 无**。
 *
 * 为什么故障优先：静音是用户自己能点的（角标就在横条右边），故障不能 ——
 * 「用户改不动的那件事」要先说。两个同时成立时只显示一条：横条只有 32px 高、
 * 一行字，叠两条等于两条都读不完。
 *
 * 为什么在策略层而不是 ui_model：这两个输入（muted / mic_fault）是运行态字段，
 * 而 ui_model 的职责是「事件 → 语义」，不是「语义 → 像素布局」。更要紧的是
 * app_ui_model 在分层表里只能依赖 app_core，它读得到 app_state，但横条属于
 * 渲染计划（disp_frame_t），归本层。
 */
static disp_strip_t strip_of(const app_state_t *state, app_scene_id_t scene,
                             disp_main_t main, bool unbind_hold)
{
    /* BOOT 期不推导：此时 muted / mic_fault 还是初值，照实画就会在开机瞬间
     * 闪一条「麦克风已关闭」。误报比不报更伤信任 —— 与 NET 角标同一条理由 */
    if (main == DISP_MAIN_BOOT) {
        return DISP_STRIP_NONE;
    }
    /* 长按进度优先于一切：它是用户此刻**正在做**的动作的回执。
     * 被别的文案顶掉，用户会以为长按没生效而松手。 */
    if (unbind_hold) {
        return DISP_STRIP_UNBIND;
    }
    if (state->mic_fault) {
        return DISP_STRIP_MIC_FAULT;
    }
    if (state->muted) {
        return DISP_STRIP_MUTE;
    }
    /* A4 最低优先级：只在 S4（非 BOOT/隐藏页、从未连上）出现。
     * S3（net_ever_up && !net_up）刻意不显示 —— 那是「连过又掉线」，
     * 说「还没连上」是假话，说「已断开」又撞 A4 的禁写。 */
    if (!state->net_ever_up && !state->net_up &&
        app_scene_shows_wifi_badge(scene)) {
        return DISP_STRIP_WIFI_NOT_CONNECTED;
    }
    return DISP_STRIP_NONE;
}

disp_hint_t disp_hint_plan(bool busy, bool quiet, bool *out_keep)
{
    if (out_keep != NULL) {
        *out_keep = true; /* 三分支里只有「常态」消费掉提示 */
    }
    if (busy) {
        /* 用户正在点选/翻页/配对/OTA：只入缓存 + 角标，画面归用户 */
        return DISP_HINT_BADGE;
    }
    if (quiet) {
        /* 免打扰：静默，不弹角标（资产已完整入库，轮播不受影响） */
        return DISP_HINT_SILENT;
    }
    if (out_keep != NULL) {
        *out_keep = false;
    }
    return DISP_HINT_BADGE;
}

disp_pair_layout_t disp_pair_layout(uint16_t screen_w, uint16_t screen_h,
                                    uint16_t aw, uint16_t ah,
                                    uint16_t bw, uint16_t bh)
{
    disp_pair_layout_t out;
    memset(&out, 0, sizeof(out));
    /* 解码失败（任一张 0 尺寸）或两张不是同一档 L1 → 不能拼版，回退单张完整适配 */
    if (aw == 0U || ah == 0U || bw == 0U || bh == 0U ||
        aw != bw || ah != bh) {
        return out;
    }
    /* 零二次缩放：只算摆放位置，绝不把 800x480 缩到 400x480。
     * 只有两张原尺寸并排放得下才拼（真机 L1 竖屏档为窄幅，合宽 ≤ 屏宽）。 */
    const uint32_t total_w = (uint32_t)aw * 2U;
    if (screen_w == 0U || screen_h == 0U ||
        total_w > (uint32_t)screen_w || (uint32_t)ah > (uint32_t)screen_h) {
        return out;
    }
    out.pair = true;
    out.w = aw;
    out.h = ah;
    out.x0 = (int16_t)(((uint32_t)screen_w - total_w) / 2U);
    out.x1 = (int16_t)((uint32_t)out.x0 + aw);
    return out;
}

disp_frame_t disp_policy_resolve(const ui_model_snapshot_t *snap,
                                 const app_state_t         *state,
                                 const disp_env_t          *env)
{
    disp_frame_t f;
    memset(&f, 0, sizeof(f));
    f.main = DISP_MAIN_BOOT;
    f.photo = DISP_PHOTO_NONE;
    f.led = LED_OFF;

    /* 缺输入按最保守处理：还没准备好的设备不该点亮背光、也不该声称有照片 */
    if (snap == NULL || state == NULL) {
        return f;
    }

    const app_scene_id_t scene = snap->scene;
    f.main = main_of(scene);

    /* ---------------- 照片区域 ---------------- */
    if (f.main == DISP_MAIN_PHOTO) {
        /*
         * 以运行态 cur_asset_id 为准，不看 snap->asset_id —— 后者是遥测副本，
         * 出问题时必须以「真正在屏上的那张」判断。
         *
         * 空串 = 场景已切到 PHOTO 但照片还没落位（命令 ack 了、commit 还没到）。
         * 这时画 LOADING 占位而不是黑屏：全黑会被当成死机。
         */
        f.photo = (state->cur_asset_id[0] != '\0') ? DISP_PHOTO_READY : DISP_PHOTO_LOADING;
    }
    /*
     * 非 PHOTO 场景一律 photo=NONE，哪怕 cur_asset_id 还留着上一张。
     * 唤醒/检索时如果沿用「有 asset 就画」，用户会以为检索结果就是旧图。
     */
    /* ---------------- 角标 ---------------- */
    /*
     * BOOT 期不画角标：此时 app_state 里 net_up 还是初值 false，
     * 照实画就是开机一瞬间闪一个"断网"图标 —— 误报比不报更伤信任。
     */
    /*
     * V1.9 T34b：角标可见性只问 app_scene_shows_wifi_badge()（§2.5 单一真源）。
     * 配网引导 / 配对 / 二维码 / WIFI_* 覆盖页都自带标题，角标不再叠在正文上；
     * 本文件不得再枚举隐藏场景。静音角标是触摸目标，仍按原逻辑显示。
     */
    const bool wifi_badge_page = app_scene_shows_wifi_badge(scene);

    if (f.main != DISP_MAIN_BOOT) {
        if (wifi_badge_page) {
            /* S3：断网角标只在「先连上过、后来又掉线」时点亮。
             * 开机到拿到 IP 有 1~4 秒，那段时间 net_up 也是 false —— 但它不是断网，
             * 是还没连上。照实画就是每次开机先闪一个灰色 wifi，用户读到「这机器有毛病」。
             * 误报比不报更伤信任。
             *
             * ⚠️ 这一行是 V1.7 A3 的误报防线，**不得合并/简化**（V1.9 风险登记）。 */
            if (state->net_ever_up && !state->net_up) {
                f.badges |= DISP_BADGE_NET;
            }

            /* S2：已连网 → 白色联网标记；可见时长由 app_display 限制为 10 秒。 */
            if (state->net_up) {
                f.badges |= DISP_BADGE_NET_ON;
            }

            /* S4：初始化完成（非 BOOT）但从未连上 → 灰色常驻。
             * 单独一条分支，**不合并进 S3 判据**：S4 是「还没连上」，
             * S3 是「连过又掉了」，把两者写成一条会让 A3 的冷启动防线失效。 */
            if (!state->net_ever_up && !state->net_up) {
                f.badges |= DISP_BADGE_NET;
            }
        }
        if (state->muted) {
            f.badges |= DISP_BADGE_MUTE;
        }
        /* 降级角标：只在**真有照片**时才点亮。
         * 检索降级但照片还没画出来时点亮，会在 THINKING 页上挂一个"结果可能不准"，
         * 而此刻屏幕上根本没有结果 —— 那是没有指代对象的标签 */
        if (snap->degraded && f.main == DISP_MAIN_PHOTO) {
            f.badges |= DISP_BADGE_DEGRADED;
        }
    }

    /* ---------------- A04 新照提示（非阻断角标） ----------------
     * 只改 badges 一个位；main / title / text / 候选条在上面已经算完，这里一个都不碰。
     * 免打扰时 hint_plan 返回 SILENT：资产照常入库、屏上不提示、不切场景。 */
    if (env != NULL && env->new_photo_hint && f.main != DISP_MAIN_BOOT) {
        bool keep = false;
        if (disp_hint_plan(env->hint_busy, env->hint_quiet, &keep) == DISP_HINT_BADGE) {
            f.badges |= DISP_BADGE_NEW_PHOTO;
        }
    }

    /* ---------------- 文字 ---------------- */
    f.show_title = (snap->title[0] != '\0');
    f.show_text = (snap->text[0] != '\0');
    /*
     * PHOTO 场景下文字照样透传：EV_CACHE_LOW_SPACE 只改 text 不改 scene，
     * 结果就是照片上要叠一条提示。这里不替它挑位置（渲染层按 main==PHOTO 画成横条），
     * 但也不许丢 —— 丢了用户就永远不知道空间不足。
     */

    /* ---------------- 进度与配对 ---------------- */
    if (f.main == DISP_MAIN_OTA) {
        f.show_progress = true;
        f.progress = (uint8_t)((snap->progress > 100U) ? 100U : snap->progress);
    }

    if (f.main == DISP_MAIN_PAIR) {
        /* 超过 6 位一律截断：屏幕只有 6 个格子，多出来的位画不出来也不该影响布局 */
        f.entry_len = (uint8_t)((snap->entry_len > 6U) ? 6U : snap->entry_len);
        /* 码字符逐位透传（截断到 6 位并保证结尾 '\0'）：渲染层据此在格子里写数字，
         * 而不是把整格涂白。空串 = 一位都没输，此时不该画出 0。 */
        for (uint8_t i = 0; i < (uint8_t)(UI_MODEL_ENTRY_MAX); i++) {
            const char c = snap->entry[i];
            f.entry[i] = (c >= '0' && c <= '9') ? c : '\0';
        }
        f.entry[UI_MODEL_ENTRY_MAX] = '\0';
        /* 什么时候该把键盘置灰：状态机此刻本来就会拒绝按键（在途/冷却/已绑定）。
         * 界面不表达这一点，用户只会以为触屏坏了 —— 而真实原因要等 15s 或 60s 才结束。 */
        f.keypad_enabled = (snap->pair_state != (uint8_t)APP_PAIR_ST_CLAIMING) &&
                           (snap->pair_state != (uint8_t)APP_PAIR_ST_LOCKED) &&
                           (snap->pair_state != (uint8_t)APP_PAIR_ST_BOUND);
    }

    /* ---------------- 候选条 ---------------- */
    /*
     * 条子只属于照片画面：THINKING / EMPTY 阶段虽然已经有候选数，但还没有可点的画面，
     * 提前把条子画出来等于让用户点一张还没到的图。
     *
     * 两个条件都不可少：
     *   cand_selecting —— 用户此刻在「挑一张」，不是在看照片。缺了它，
     *                     搜过一次之后条子永远退不场，底部 1/5 从此被占；
     *   cand_count > 1 —— 单张没有可挑的，直接铺满（见 cand_layout.h）。
     */
    if (f.main == DISP_MAIN_PHOTO && env != NULL && env->cand_selecting &&
        snap->cand_count > 1U) {
        f.show_strip = true;
        f.cand_count = snap->cand_count;
        /* 页码 clamp 到这里而不是信任调用方：翻页发生在触摸回调里，
         * 而候选可能刚被新一轮结果截短（第 2 页变没了），此时旧页码越界。 */
        const uint8_t pages = cand_page_count(snap->cand_count);
        uint8_t       page = (env != NULL) ? env->cand_page : 0U;
        if (pages > 0U && page >= pages) {
            page = (uint8_t)(pages - 1U);
        }
        f.strip_page = page;
    }

    /* ---------------- 顶部常驻横条 ---------------- */
    /* 放在最后算：它要读 f.main（BOOT 不画），而 f.main 可能被上面的分支改过 */
    f.strip_hint = strip_of(state, scene, f.main, snap->unbind_hold);

    /* ---------------- Wi-Fi 扫描态按钮 ---------------- */
    /* 只在 SCAN 页出「再扫一次」：列表 / 密码页同一块坐标是列表行 / 键盘。
     * 用 scene 而不是 title 文案判断 —— 文案可改，场景枚举是契约。 */
    f.wifi_scan = (f.main == DISP_MAIN_WIFI && scene == SCENE_WIFI_SCAN);

    /* ---------------- 灯与背光 ---------------- */
    f.led = led_of(scene, f.main);
    if (env != NULL && (!env->led_enabled || env->led_force_off)) {
        /* 灯全关：只清灯，其余字段不动 —— 语义必须完整落在屏幕上 */
        f.led = LED_OFF;
    }
    if (f.led.on && (f.led.r | f.led.g | f.led.b) == 0) {
        f.led.on = false; /* 颜色全 0 却声称亮着，驱动侧会当成"亮了但看不见" */
    }

    /* 背光是计划的函数，不允许渲染层私自点亮（上电花屏的老问题）。 */
    if (env == NULL || !env->panel_ready || !env->first_frame) {
        f.backlight_pct = DISP_BACKLIGHT_OFF;
    } else if (env->screen_off) {
        f.backlight_pct = DISP_BACKLIGHT_OFF;
    } else if (env->night_dim) {
        f.backlight_pct = DISP_BACKLIGHT_DIM;
    } else {
        f.backlight_pct = DISP_BACKLIGHT_FULL;
    }
    f.backlight = f.backlight_pct > DISP_BACKLIGHT_OFF;

    return f;
}

bool disp_frame_equal(const disp_frame_t *a, const disp_frame_t *b)
{
    if (a == b) {
        return true;
    }
    if (a == NULL || b == NULL) {
        return false;
    }
    return a->main == b->main &&
           a->photo == b->photo &&
           a->badges == b->badges &&
           a->show_title == b->show_title &&
           a->show_text == b->show_text &&
           a->show_progress == b->show_progress &&
           a->progress == b->progress &&
           a->entry_len == b->entry_len &&
           /* ⚠️ 码字符必须比：位数相同但某一位换了数字（用户删一位重输）时，
            * 只比 length 会判定「无变化」，屏上停在上一个数字。 */
           memcmp(a->entry, b->entry, sizeof(a->entry)) == 0 &&
           a->show_strip == b->show_strip &&
           a->cand_count == b->cand_count &&
           a->strip_page == b->strip_page &&
           a->keypad_enabled == b->keypad_enabled &&
           /* ⚠️ strip_hint 必须进比较：它不进帧，用户点角标切换静音后
            * scene / cand_count 都没变，帧比较判定"无变化"，横条就永远不出现 /
            * 永远不消失 —— 而屏上唯一能解释「为什么喊它没反应」的就是这条横条。
            * （这正是 disp_policy.h 里那句 T03 备注要求在这里补上的东西。） */
           a->strip_hint == b->strip_hint &&
           a->led.on == b->led.on &&
           a->led.r == b->led.r &&
           a->led.g == b->led.g &&
           a->led.b == b->led.b &&
           a->led.period_ms == b->led.period_ms &&
           a->backlight == b->backlight &&
           /* 背光等级变化必须触发一次重绘，否则夜间切档停在上一个亮度计划 */
           a->backlight_pct == b->backlight_pct &&
           /* 「再扫一次」按钮显隐：搜索中 → 没找到 的切换就靠这一位到渲染层 */
           a->wifi_scan == b->wifi_scan;
}

