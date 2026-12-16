/**
 * app_touch.c — GT1151 触摸面板（M0 HIL-03）
 *
 * 分工：
 *   touch_policy.c  纯逻辑：一对坐标 + 条几何 → 语义动作（host 可断言）
 *   本文件           面板 bring-up、把「按下/抬起」凑成一对、把动作变成副作用
 *
 * 为什么不用 esp_lvgl_port 的 lvgl_port_add_touch：它每次采样只填「当前触点」，
 * 按下点不留 —— 而「点选」和「翻页」看的是一对坐标（起点→终点）。自己建 indev
 * 只多二十行，换来的是判据继续留在 touch_policy 里，而不是散进回调。
 *
 * 为什么本文件不起任务：任务表（app_task.c）里没有 touch 一行，这是刻意的 ——
 * 触摸不在实时域，采样跟着 LVGL 的 indev 定时器走（20ms），周期由渲染驱动。
 * 多一个任务只会多一份栈和一次上下文切换，换不来任何确定性。
 */
#include "app_touch.h"

#include <string.h>

#include "app_core.h"
#include "cand_layout.h"
#include "keypad.h"
#include "wifi_kbd.h"
#include "touch_policy.h"

#if CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
#include "dev_lcd_touch.h"
#include "esp_board_device.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#endif

#include "esp_lcd_touch.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"

static const char *TAG = "app_touch";

/** indev 采样周期。这块板子的触摸 int_gpio_num=-1，没有中断可用，只能轮询。
 *  20ms 意味着短于 20ms 的点按可能整个丢掉（控制器不缓存历史触点）；
 *  人手点一下是 80~150ms，裕量够用。 */
#define TOUCH_READ_MS 20

static esp_lcd_touch_handle_t s_tp;
static lv_indev_t            *s_indev;

/* 一次手势只存三个量：按下点、最新点、按下时刻 */
static bool    s_down;
static int16_t s_press_x;
static int16_t s_press_y;
static int16_t s_last_x;
static int16_t s_last_y;
static int64_t s_press_us;

/* 长按（仅在 PHOTO / IDLE 上生效）。
 *
 * 为什么在按下那一刻就把「这场手势允不允许长按」定死：长按判据要读场景，
 * 而 indev_read 跑在 LVGL 任务里、每 20ms 一次。按一次读一次足够，
 * 而且按下时定死的语义更稳 —— 手势进行到一半场景被网络事件切走时，
 * 不该突然从「按住解绑」变成「按住没意义」再变回来。 */
static touch_hold_t s_hold_stage;
static bool         s_hold_enabled;

/** 当前的候选条几何。与 display 用的是同一个函数、同一份 count/page —— 不可能错位 */
static cand_strip_t current_strip(void)
{
    return cand_strip_layout(app_cand_count(), app_cand_page(), CAND_PANEL_W, CAND_PANEL_H);
}

static void apply_action(touch_action_t a)
{
    switch (a.act) {
    case TOUCH_ACT_SELECT: {
        /* 先退出选择态再发选图：屏上立刻退回满屏，用户看得到「我选了」的结果。
         * 候选表**不动** —— 选错了只要轻触照片就能召回重挑。 */
        app_cand_select_end();
        app_event_t ev = {0};
        ev.id = EV_UI_SELECT;
        ev.len = 1;
        ev.p.raw[0] = a.index;
        const app_err_t err = app_event_post(&ev);
        if (err != APP_OK) {
            /* 总线满：点选丢了。不重试 —— 用户会再点一次，
             * 而在这里重试等于把触摸回调拖成阻塞路径。 */
            APP_LOGW(TAG, "select_dropped", "index=%u err=%d", (unsigned)a.index, (int)err);
        }
        APP_LOGI(TAG, "select", "index=%u err=%d", (unsigned)a.index, (int)err);
        break;
    }

    case TOUCH_ACT_PAGE_NEXT:
        app_cand_page_next();
        app_cand_select_touch(); /* 还在挑：刷新闲置计时，别翻到第 2 页就被收回 */
        break;

    case TOUCH_ACT_PAGE_PREV:
        app_cand_page_prev();
        app_cand_select_touch();
        break;

    case TOUCH_ACT_RECALL: {
        /* 观看态轻触照片：把上一轮候选重新叫出来。
         * 没候选时 begin 内部就返回 false，屏上不会有任何变化。 */
        const bool ok = app_cand_select_begin();
        APP_LOGI(TAG, "recall", "ok=%d count=%u", (int)ok, (unsigned)app_cand_count());
        break;
    }

    case TOUCH_ACT_NONE:
    default:
        break;
    }
}

app_err_t touch_handle_gesture(int16_t x0, int16_t y0, int16_t x1, int16_t y1)
{
    app_state_t st;
    memset(&st, 0, sizeof(st));
    if (app_state_get(&st) != APP_OK) {
        return APP_ERR_INVALID_STATE;
    }

    const uint32_t ms = (uint32_t)((esp_timer_get_time() - s_press_us) / 1000);

    /* Wi-Fi 覆盖页的右上角「返回」出口（A10：进得去也要出得来）。
     *
     * 必须判在列表 / 键盘 / 候选条**所有场景分支之前**：SCAN 页原本没有任何
     * 专属分支，会一路落到下面的 `scene != SCENE_PHOTO` 直接 return。覆盖页期间
     * Wi-Fi 角标被 app_scene_shows_wifi_badge() 隐藏，这块 y=12..56 的空区
     * 才复用成返回键；照片页同位置仍是角标，所以闸门只用
     * app_scene_is_wifi_overlay()，不能拿「角标没画」反推。
     *
     * 只发已有的 EV_WIFI_CLOSE（无载荷）：app_wifisetup 收到即 cancel（清密码 /
     * 停轮询），app_ui_model 收到即恢复照片，两个订阅者都有完整收尾，不新增事件。 */
    if (app_scene_is_wifi_overlay((app_scene_id_t)st.scene) &&
        touch_policy_wifi_back(CAND_PANEL_W, CAND_PANEL_H, x0, y0)) {
        app_event_t ev = {0};
        ev.id  = EV_WIFI_CLOSE;
        ev.len = 0;
        const app_err_t err = app_event_post(&ev);
        APP_LOGI(TAG, "wifi_back", "x=%d y=%d scene=%u err=%d",
                 (int)x0, (int)y0, (unsigned)st.scene, (int)err);
        if (err != APP_OK) {
            APP_LOGW(TAG, "wifi_back_dropped", "scene=%u", (unsigned)st.scene);
        }
        return APP_OK;
    }

    /* 确认弹窗：整屏只有两个可点区域，其它地方点了什么都不做（弹窗不消失）。
     * 判在麦克风角标之前 —— 角标此刻被遮罩盖住了，看上去就点不到。 */
    if (st.scene == (uint8_t)SCENE_CONFIRM_UNBIND) {
        const uint8_t hit = touch_policy_confirm(CAND_PANEL_W, CAND_PANEL_H, x0, y0);
        APP_LOGI(TAG, "confirm_tap", "x=%d y=%d hit=%u", (int)x0, (int)y0, (unsigned)hit);
        if (hit == (uint8_t)UI_CONFIRM_HIT_NONE) {
            return APP_OK;
        }
        app_event_t ev = {0};
        ev.id  = EV_UI_UNBIND_CHOICE;
        ev.len = 1;
        ev.p.raw[0] = (hit == (uint8_t)UI_CONFIRM_HIT_OK) ? 1 : 0;
        if (app_event_post(&ev) != APP_OK) {
            /* 总线满：这次选择丢了。不重试 —— 用户看到弹窗还在，会再点一次；
             * 而在这里重试等于把 LVGL 任务拖成阻塞路径。 */
            APP_LOGW(TAG, "confirm_dropped", "hit=%u", (unsigned)hit);
        }
        return APP_OK;
    }

    /* 麦克风角标：**常驻、与场景无关**，所以判在场景分支之前。
     *
     * 这条路径修掉的是用户最直接的困惑：未绑定的设备默认静音（隐私基调），
     * 而配对页上原本没有任何地方能开麦 —— 用户喊了没反应，屏上也没有解释。
     * 现在角标可点、横条说明原因（DISP_STRIP_MUTE）。
     *
     * 只发事件不直接调 audio_mic_enable()：静音的唯一写者是 app_voice，
     * 它要在自己的任务里做（audio_mic_enable 内含 vTaskDelay(40ms)，
     * 而本回调处在 LVGL 任务上下文）。 */
    if (touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, x0, y0)) {
        app_event_t ev = {0};
        ev.id  = EV_VOICE_MUTE_TOGGLE;
        ev.len = 0;
        const app_err_t err = app_event_post(&ev);
        APP_LOGI(TAG, "mic_badge", "x=%d y=%d err=%d", (int)x0, (int)y0, (int)err);
        if (err != APP_OK) {
            /* 总线满：用户点了一下没反应，只能再点一次。不在这里重试 ——
             * 重试等于把触摸回调拖成阻塞路径 */
            APP_LOGW(TAG, "mute_toggle_dropped", "err=%d", (int)err);
        }
        return APP_OK;
    }

    /* Wi-Fi 状态图标入口。
     *
     * 隐藏页不判：可见性只问 app_scene_shows_wifi_badge()（§2.5 单一真源），
     * 本文件不得再枚举场景 —— 否则 display 与 touch 的隐藏清单会各长一份。
     * 页面看不到角标却还能点中，是比"点了没反应"更糟的隐形入口。
     *
     * 已绑定设备点击后打开 Wi-Fi 设置；未绑定设备只回原配网引导。
     * 本层只转发事件，扫描由 app_wifisetup 处理。 */
    const bool wifi_badge_active =
        !st.net_up || app_wifi_connected_badge_visible(&st, esp_timer_get_time());
    if (wifi_badge_active && app_scene_shows_wifi_badge((app_scene_id_t)st.scene)) {
        const touch_wifi_action_t wa = touch_policy_wifi_badge(
            CAND_PANEL_W, CAND_PANEL_H, x0, y0, st.paired);
        if (wa != TOUCH_WIFI_NONE) {
            app_event_t ev = {0};
            ev.id  = (wa == TOUCH_WIFI_OPEN) ? EV_UI_WIFI_OPEN : EV_UI_PROV_HINT;
            ev.len = 0;
            const app_err_t err = app_event_post(&ev);
            APP_LOGI(TAG, "wifi_badge", "x=%d y=%d act=%d err=%d",
                     (int)x0, (int)y0, (int)wa, (int)err);
            if (err != APP_OK) {
                /* 总线满：这次点击丢了。不重试 —— 用户再点一次即可。 */
                APP_LOGW(TAG, "wifi_badge_dropped", "act=%d", (int)wa);
            }
            return APP_OK;
        }
    }

    /* V1.9 T36：Wi-Fi 列表与密码页只接收专用事件，不复用候选条或配对键盘。 */
    /* A8/A13：扫描态（搜索中 / 没找到 / 出问题）的「再扫一次」出口。
     * 必须判在列表 / 密码分支之前（它们共用同一块屏幕中部坐标）：
     * 只有 app_scene_is_wifi_scan() 为真时这里才把 y=150..214 解释成重扫。
     * 复用 EV_UI_WIFI_OPEN（与点灰标同一条事件：ui_model 清旧列表并回「正在搜索」，
     * app_wifisetup 重新 begin_scan），不新增事件、不新建状态。 */
    if (app_scene_is_wifi_scan((app_scene_id_t)st.scene) &&
        touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, x0, y0)) {
        app_event_t ev = {0};
        ev.id  = EV_UI_WIFI_OPEN;
        ev.len = 0;
        const app_err_t err = app_event_post(&ev);
        APP_LOGI(TAG, "wifi_retry", "x=%d y=%d err=%d", (int)x0, (int)y0, (int)err);
        if (err != APP_OK) {
            APP_LOGW(TAG, "wifi_retry_dropped", "x=%d y=%d", (int)x0, (int)y0);
        }
        return APP_OK;
    }

    if (app_scene_is_wifi_list((app_scene_id_t)st.scene)) {
        const int16_t row = touch_policy_wifi_list_row(
            CAND_PANEL_W, CAND_PANEL_H, x0, y0);
        if (row >= 0) {
            app_event_t ev = {0};
            ev.id = EV_WIFI_SELECT;
            ev.len = 1;
            ev.p.raw[0] = (uint8_t)row;
            (void)app_event_post(&ev);
        }
        return APP_OK;
    }

    if (app_scene_is_wifi_password((app_scene_id_t)st.scene)) {
        const wifi_kbd_t kbd = wifi_kbd_layout(CAND_PANEL_W, CAND_PANEL_H);
        const uint8_t key = wifi_kbd_hit(&kbd, x0, y0);
        if (key != WIFI_KEY_NONE) {
            app_event_t ev = {0};
            ev.id = EV_WIFI_KEY;
            ev.len = 1;
            ev.p.raw[0] = key;
            (void)app_event_post(&ev);
        }
        return APP_OK;
    }

    /* 配对场景：屏上是数字键盘，点和候选条无关。场景判断放在这里而不是让上层
     * 分两个入口 —— 触摸回调不该知道"现在哪一页"，只该知道"这个坐标意味着什么"。 */
    if (st.scene == (uint8_t)SCENE_PAIR) {
        const keypad_t kp = keypad_layout(CAND_PANEL_W, CAND_PANEL_H);
        const uint8_t  k  = keypad_hit(&kp, x0, y0);
        APP_LOGI(TAG, "pair_key", "x=%d y=%d key=%u ms=%u", (int)x0, (int)y0, (unsigned)k,
                 (unsigned)ms);
        if (k != KP_KEY_NONE) {
            app_event_t ev = {0};
            ev.id = EV_PAIR_KEY;
            ev.len = 1;
            ev.p.raw[0] = k;
            if (app_event_post(&ev) != APP_OK) {
                APP_LOGW(TAG, "pair_key_dropped", "key=%u", (unsigned)k);
            }
        }
        return APP_OK;
    }

    /* 只有照片画面才有候选条。THINKING / EMPTY / NOTICE 上条子根本没画，
     * 却仍然能按几何命中 —— 用户在「网络不通」的提示页上点一下屏幕底部，
     * 就会静悄悄换掉照片，而那一页上他根本看不到任何格子。
     * 判在 cand_strip 之前：这一层管的是「这个坐标此刻意味着什么」，
     * 而答案首先取决于"屏上有没有那条子"。 */
    if (st.scene != (uint8_t)SCENE_PHOTO) {
        return APP_OK;
    }

    const cand_strip_t s = current_strip();
    /* 选择态每场手势现读：条子显隐由它决定，命中判据必须用同一个值，
     * 否则「条子看不见却点得中」—— 用户点一下照片底部就静悄悄换了张图。 */
    const bool selecting = app_cand_selecting();

    /*
     * 观看态左右滑 = 浏览缓存里的照片（EV_PHOTO_BROWSE）。
     *
     * 为什么判在这里、判在 tap 之前：这场手势在观看态**不可能**同时是点击
     * （判据门槛 48px 与水平朝向，点击的位移只有几个像素）。而观看态此前对滑动
     * 完全不响应，于是缓存里那几百张照片在设备上没有入口 —— 用户滑十几次，
     * 固件每场手势都收到、每次都返回 NONE，屏幕上纹丝不动。
     *
     * 只发方向不发下标：索引里有哪些照片、当前在第几张，都属于 storage / photo 域，
     * 触摸层不该去读缓存索引（读缓存的主人是 app_photo）。
     */
    const int browse_dir = swipe_to_browse((int16_t)(x1 - x0), (int16_t)(y1 - y0), selecting);
    if (browse_dir >= 0) {
        app_event_t ev = {0};
        ev.id  = EV_PHOTO_BROWSE;
        ev.len = 1;
        ev.p.raw[0] = (uint8_t)browse_dir;
        const app_err_t err = app_event_post(&ev);
        /* 这条日志是「滑动到底有没有被认出来」的唯一证据：
         * 之前现场只有 act=0 strip=0 sel=0 的 gesture 行，看不出手势是被判掉了
         * 还是根本没收到。msg 里带 dx/dy，能直接对上门槛与朝向。 */
        APP_LOGI(TAG, "browse_swipe", "dx=%d dy=%d dir=%d err=%d",
                 (int)(x1 - x0), (int)(y1 - y0), browse_dir, (int)err);
        if (err != APP_OK) {
            /* 总线满：这一下滑动丢了。不重试 —— 用户再滑一次即可，
             * 在这里重试等于把 LVGL 任务拖成阻塞路径。 */
            APP_LOGW(TAG, "browse_dropped", "dir=%d", browse_dir);
        }
        return APP_OK;
    }

    /* 先判滑，不成再判点：翻页门槛（≥48px 且偏水平）比点选严得多，
     * 两条判据不会同时成立，顺序只影响可读性不影响结果。 */
    touch_action_t a = touch_policy_swipe(&s, selecting, x0, y0, x1, y1);
    if (a.act == TOUCH_ACT_NONE) {
        /* 命中用**按下点**：抬手时手指总会挪几像素，不该因此换一格 */
        a = touch_policy_tap(&s, selecting, x0, y0);
    }

    /* 每对坐标留一行：没这条日志，现场「点了没反应」只能靠猜。
     * 带上条几何，一眼能分辨是「没命中」还是「条根本没画」。 */
    APP_LOGI(TAG, "gesture", "x0=%d y0=%d x1=%d y1=%d ms=%u act=%d idx=%u strip=%d sel=%d page=%u/%u cell=%dx%d y=%d",
             (int)x0, (int)y0, (int)x1, (int)y1, (unsigned)ms, (int)a.act, (unsigned)a.index,
             (int)s.visible, (int)selecting, (unsigned)s.page, (unsigned)s.pages,
             (int)s.cell_w, (int)s.cell_h, (int)s.strip_y);

    apply_action(a);
    return APP_OK;
}

#if CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
/* ---- 长按：事件的发法与推进。判定在 touch_policy_hold ---- */
static void post_hold(bool on)
{
    app_event_t ev = {0};
    ev.id  = EV_UI_UNBIND_HOLD;
    ev.len = 1;
    ev.p.raw[0] = on ? 1U : 0U;
    if (app_event_post(&ev) != APP_OK) {
        /* 丢了会让横条停在上一态：松手不消失 / 按住不出现。
         * 下一场手势会重新发一次正确值，所以不值得在渲染任务里重试。 */
        APP_LOGW(TAG, "hold_dropped", "on=%d", (int)on);
    }
}

static void post_unbind_ask(void)
{
    app_event_t ev = {0};
    ev.id  = EV_UI_UNBIND_ASK;
    ev.len = 0;
    if (app_event_post(&ev) != APP_OK) {
        APP_LOGW(TAG, "ask_dropped", "");
    }
}

/**
 * 长按推进。只在按住期间调用；一次手势里 stage 只会往上走或回 NONE。
 *
 * 只有 PHOTO / IDLE 允许长按：配对页（键盘）、升级页（进度环）、确认页（已经
 * 在问同一件事）上再叠一层解绑确认，用户根本分不清自己在确认什么。
 */
static void poll_hold(void)
{
    if (!s_hold_enabled) {
        return;
    }
    const uint32_t hold_ms = (uint32_t)((esp_timer_get_time() - s_press_us) / 1000);
    const touch_hold_t stage =
        touch_policy_hold(hold_ms, s_press_x, s_press_y, s_last_x, s_last_y);
    if (stage == s_hold_stage) {
        return;
    }

    if (stage == TOUCH_HOLD_HINT) {
        post_hold(true);
        APP_LOGI(TAG, "hold_hint", "ms=%u", (unsigned)hold_ms);
    } else if (stage == TOUCH_HOLD_FIRE) {
        /* 弹窗自己会说清要做什么，横条让位 */
        post_hold(false);
        post_unbind_ask();
        APP_LOGI(TAG, "hold_fire", "ms=%u", (unsigned)hold_ms);
    } else if (s_hold_stage == TOUCH_HOLD_HINT) {
        /* 手指移开或松手：收起提示。判 HINT 而不是无条件发，
         * 是为了不在「刚按下还没到 1.2s」时无意义地刷事件 */
        post_hold(false);
    }
    s_hold_stage = stage;
}

/**
 * LVGL indev 读取回调（LVGL 任务上下文，已持锁）。
 *
 * 唯一职责：把面板的「当前触点」变成 LVGL 的 press/release，并在抬起的那一次
 * 把两个端点交给 touch_handle_gesture。不做任何判定 —— 判定在 touch_policy。
 */
static void indev_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;

    bool                       touched = false;
    uint8_t                    cnt     = 0;
    esp_lcd_touch_point_data_t pt;

    memset(&pt, 0, sizeof(pt));
    if (s_tp != NULL &&
        esp_lcd_touch_read_data(s_tp) == ESP_OK &&
        esp_lcd_touch_get_data(s_tp, &pt, &cnt, 1) == ESP_OK &&
        cnt > 0) {
        touched  = true;
        s_last_x = (int16_t)pt.x;
        s_last_y = (int16_t)pt.y;
    }

    if (s_down) {
        poll_hold(); /* 只读时钟与静态量，不碰任何 LVGL 对象 */
    }

    if (touched && !s_down) {
        /* 熄屏唤醒锁：按下瞬间记录用户输入，夜间策略据此给 5 分钟低亮。
         * 只写 app_core 的一个单调毫秒值，不碰 LVGL、不发布事件。 */
        app_core_note_user_input();
        s_down     = true;
        s_press_x  = s_last_x;
        s_press_y  = s_last_y;
        s_press_us = esp_timer_get_time();
        s_hold_stage = TOUCH_HOLD_NONE;

        /* 按下这一刻决定「这场手势允不允许长按」：只有照片页与待机页允许。
         * 状态读不到就按不允许处理 —— 宁可长按没反应，也不要在配对页上
         * 突然弹出解绑框。 */
        app_state_t st;
        memset(&st, 0, sizeof(st));
        s_hold_enabled = (app_state_get(&st) == APP_OK) &&
                         (st.scene == (uint8_t)SCENE_PHOTO || st.scene == (uint8_t)SCENE_IDLE);
    } else if (!touched && s_down) {
        s_down = false;
        if (s_hold_stage != TOUCH_HOLD_NONE) {
            /* 已经进入长按：抬起只是结束长按，**不再当成一次点击**。
             * 否则按住 1.5 秒松手会顺带选中手指底下那张照片。 */
            if (s_hold_stage == TOUCH_HOLD_HINT) {
                post_hold(false);
            }
            s_hold_stage = TOUCH_HOLD_NONE;
        } else {
            (void)touch_handle_gesture(s_press_x, s_press_y, s_last_x, s_last_y);
        }
    }

    data->point.x          = s_last_x;
    data->point.y          = s_last_y;
    data->state            = touched ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->continue_reading = false;
}

static esp_err_t indev_create(void)
{
    lv_display_t *disp = lv_display_get_default();
    if (disp == NULL) {
        return ESP_ERR_INVALID_STATE; /* display 还没接，indev 挂不上去 */
    }

    /* 建 LVGL 对象必须持锁：本函数在 app_main 上下文，不在 LVGL 任务里 */
    if (!lvgl_port_lock(500)) {
        return ESP_ERR_TIMEOUT;
    }

    s_indev = lv_indev_create();
    if (s_indev == NULL) {
        lvgl_port_unlock();
        return ESP_ERR_NO_MEM;
    }
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, indev_read);
    lv_indev_set_display(s_indev, disp);

    /* 采样周期：默认 30ms 跟着渲染走也能用，20ms 把「极短点按」的丢失窗口
     * 压到人手感知不到的范围 */
    lv_timer_t *rt = lv_indev_get_read_timer(s_indev);
    if (rt != NULL) {
        lv_timer_set_period(rt, TOUCH_READ_MS);
    }

    lvgl_port_unlock();
    return ESP_OK;
}
#endif /* CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT */

/**
 * 上电顺序：必须先 display_init（LVGL + 面板），再 touch_init —— indev 要挂到
 * lvgl_port 建出来的 display 上。app_main 里的 stage 顺序据此排。
 */
app_err_t touch_init(void)
{
    s_tp    = NULL;
    s_down  = false;
    s_indev = NULL;

#if !CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
    APP_LOGW(TAG, "not_configured", "hint=idf.py gen-bmgr-config -b esp32_s31_korvo1");
    return APP_ERR_NOT_SUPPORTED;
#else
    const esp_err_t derr = esp_board_device_init(ESP_BOARD_DEVICE_NAME_LCD_TOUCH);
    if (derr != ESP_OK) {
        /* 设备初始化里做的就是「I2C 上按 0x14 探测」，探测不到即此错。
         * 触摸与显示是两条独立通路：这里失败屏仍能画，只是没人能点。 */
        APP_LOGW(TAG, "panel_fail", "err=%d hint=i2c_probe_0x14", (int)derr);
        return APP_ERR_MOUNT;
    }

    dev_lcd_touch_handles_t *h = NULL;
    if (esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_LCD_TOUCH, (void **)&h) != ESP_OK ||
        h == NULL || h->touch_handle == NULL) {
        APP_LOGW(TAG, "handle_fail", "stage=handle");
        return APP_ERR_MOUNT;
    }
    s_tp = h->touch_handle;

    const esp_err_t ierr = indev_create();
    if (ierr != ESP_OK) {
        APP_LOGW(TAG, "indev_fail", "err=%d hint=display_not_ready", (int)ierr);
        s_tp = NULL;
        return APP_ERR_MOUNT;
    }

    APP_LOGI(TAG, "ready", "x_max=%u y_max=%u max_pts=%d read_ms=%d",
             (unsigned)s_tp->config.x_max, (unsigned)s_tp->config.y_max,
             (int)CONFIG_ESP_LCD_TOUCH_MAX_POINTS, TOUCH_READ_MS);
    return APP_OK;
#endif
}

esp_lcd_touch_handle_t touch_get_handle(void)
{
    return s_tp;
}
