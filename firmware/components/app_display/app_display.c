/**
 * app_display.c — 屏幕输出（开发文档 §1.2）
 *
 * 分工：
 *   disp_policy.c    纯逻辑：快照 + 运行态 + 环境 → 渲染计划（无屏可测）
 *   app_display_ui.c 纯布局：把计划落到 LVGL 控件（不碰 esp_lcd）
 *   本文件           驱动：BSP 面板 → LVGL 端口 → 33ms 拉快照 → 交给布局
 *
 * 为什么分成三层：黑屏、旧图冒充新图、提示文案被吞掉，这三类 bug 都是纯判断问题，
 * 只能上板才看得见就太贵了。判断下沉到 disp_policy，布局下沉到 ui，本文件只剩「接线」。
 */
#include "app_display.h"

#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "app_als.h"
#include "app_core.h"
#include "display_config.h"
#include "app_display_ui.h"
#include "app_ui_model.h"
#include "cand_layout.h" /* 候选条几何：决定本页有几格要解缩略图 */
#include "night_policy.h"
#include "photo_view.h"
#include "photo_retry.h"
#include "icons/default_photo.h"

/* 面板一律由 BSP 的 `display_lcd` 设备描述（800x480 RGB565、PCLK/DE/HS/VS 与 16 根数据线
 * 全在 board_devices.yaml 里）。固件不写第二份引脚表 —— 改了板却没改这里是最难查的故障。 */
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
#include "dev_display_lcd.h"
#include "esp_board_device.h"
#include "esp_board_manager_defs.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lvgl_port.h"
#endif

static const char *TAG = "app_display";

/* 字库在 app_display/fonts 下。这里只声明、不定义，用于开机自检：
 * 字形取不到时屏上不会报错，只会「框都在、字没有」，所以必须能自证一次。 */
LV_FONT_DECLARE(ui_font_28);

/* 30fps：与 app_task.c 冻结表里 display 任务的 deadline（33ms 一帧）对应 */
#define DISP_TICK_MS  33

#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
static esp_lcd_panel_handle_t s_panel;
static lv_display_t          *s_disp;
static uint16_t               s_w;
static uint16_t               s_h;
static int                    s_fb_count;
#endif

static disp_env_t   s_env;
static disp_frame_t s_last;
static bool         s_has_last = false;
/* 主图加载失败的有界重试状态（见 photo_retry.h；真机 SD DMA OOM 的修复） */
static photo_retry_t s_photo_retry;
static uint32_t     s_last_asset_revision;
/* 夜间策略状态：1Hz 节拍更新，与 33ms 帧回调解耦。 */
static night_policy_t s_night;
static float          s_lux = -1.0f; /* <0 = 尚无有效照度 */
/* 文字不在 disp_frame_t 里（它只带「有没有字」），但字变了同样得重绘：
 * 例如「正在找照片」→「没有找到照片」只换文案不换布局，光比 frame 会漏掉。 */
static char         s_last_title[UI_MODEL_TITLE_MAX];
static char         s_last_text[UI_MODEL_TEXT_MAX];
/* asset 也必须参与「要不要重绘」的比较：两张照片可能标题/正文完全一样，
 * 只比 frame 会让第二张永远不换像素 —— 屏上一直是第一张。 */
static char         s_last_asset[UI_MODEL_ASSET_MAX];
/* A04：新照提示只置一个标志，绝不在事件回调里切场景/改正文（回调有 5ms 期限） */
static volatile bool s_new_photo_hint;

static void on_new_photo_hint(const app_event_t *ev, void *ctx)
{
    (void)ev;
    (void)ctx;
    s_new_photo_hint = true;
}

static void log_frame(const char *why, const disp_frame_t *f)
{
    /* strip / cnt 一定要打：候选条的显隐与张数是「观看态 / 选择态」唯一的外部证据。
     * 不打这两个字段，现场只会看到「条子没了」，无法分辨是超时收回、点选退场，
     * 还是根本没画出来 —— 而这三件事的修法完全不同。 */
    APP_LOGI(TAG, "frame", "why=%s main=%d photo=%d badges=%u prog=%u entry=%u led=%d bl=%d strip=%d cnt=%u pg=%u",
             why, (int)f->main, (int)f->photo, (unsigned)f->badges, (unsigned)f->progress,
             (unsigned)f->entry_len, (int)f->led.on, (int)f->backlight,
             (int)f->show_strip, (unsigned)f->cand_count, (unsigned)f->strip_page);
}

static void post_photo_render_result(uint32_t revision, bool success)
{
    app_event_t ev = {0};
    ev.id = EV_PHOTO_RENDER_RESULT;
    ev.len = 5U;
    memcpy(ev.p.raw, &revision, sizeof(revision));
    ev.p.raw[4] = success ? 1U : 0U;
    const app_err_t err = app_event_post(&ev);
    if (err != APP_OK) {
        APP_LOGW(TAG, "render_result_post_fail", "revision=%u result=%d err=%d",
                 (unsigned)revision, (int)success, (int)err);
    }
}

#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
static bool s_wdt_joined;

/**
 * LVGL 定时回调（在 LVGL 端口任务上下文、已持锁）。
 *
 * 不用自己的 display 任务：任务表里 display 那一行的核/优先级/栈直接喂给
 * lvgl_port_init，由端口代建渲染任务 —— 表仍是唯一真相，但循环体归 LVGL。
 *
 * 看门狗：表里 display 是实时域 + wdt=true，而 app_task_create 的订阅路径管不到
 * 端口建的任务。首次回调已经在这个任务上下文里，走 app_core 的自订阅入口
 * （订阅动作只允许出现在 app_task.c，CI 门禁会拦下这里直接写 esp_task_wdt_add）。
 */
static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_wdt_joined) {
        s_wdt_joined = (app_task_wdt_self_join() == APP_OK);
    }
    if (s_wdt_joined) {
        (void)esp_task_wdt_reset();
    }
    display_tick();
}

/**
 * 1Hz 熄屏节拍。 ALS 用非阻塞轮询：第一拍发起积分，第二拍取数，
 * 最坏单笔 I2C 10ms，不会吃掉 display 任务的 33ms 帧期限。
 *
 * 所有输入现读现用：照度来自 als_poll_lux，小时来自 libc（时间由 SNTP 同步），
 * 唤醒锁来自 app_core 记录的最后一次用户输入，busy 由场景直接推断。
 * 这里只写 s_env 的渲染输入，不直接碰背光/灯硬件 —— 背光仍是计划的函数。
 */
static void power_timer_cb(lv_timer_t *t)
{
    (void)t;

    float lux;
    if (als_poll_lux(&lux) == APP_OK) {
        s_lux = lux;
    }

    night_input_t in;
    memset(&in, 0, sizeof(in));
    in.now_ms = app_core_uptime_ms();
    in.lux = s_lux;
    in.time_valid = app_core_local_hour(&in.hour);
    in.last_wake_ms = app_core_last_input_ms();
    in.wake_valid = in.last_wake_ms != 0U;

    app_state_t st;
    if (app_state_get(&st) == APP_OK) {
        const uint8_t sc = st.scene;
        in.busy = (sc == (uint8_t)SCENE_NET_CONFIG || sc == (uint8_t)SCENE_PAIR ||
                   sc == (uint8_t)SCENE_OTA || sc == (uint8_t)SCENE_CONFIRM_UNBIND ||
                   sc == (uint8_t)SCENE_LISTENING ||
                   sc == (uint8_t)SCENE_VOICE_RECORDING || sc == (uint8_t)SCENE_THINKING);
    }

    const night_output_t out = night_policy_update(&s_night, &in);
    s_env.screen_off    = (out.backlight_pct == 0U);
    s_env.night_dim     = (out.backlight_pct == NIGHT_DIM_PCT);
    s_env.led_force_off = out.led_off;
    display_tick();
}
#endif

/**
 * 打一行 LVGL 堆余量。
 *
 * 2026-12-10 起 LVGL 对象堆已迁到 PSRAM（lv_mem_psram.c），这条日志的口径
 * 从「LVGL 独占池用量」变成「PSRAM 全局余量」。常态化打的理由换成两条：
 *   ① PSRAM 与照片缓存 / voice_rec / AFE 共用，谁把峰值吃掉要看得见；
 *   ② `largest` 掉下来（碎片化）时新控件会分不到连续块，和内部 RAM 是同一个坑。
 *
 * 原来的诊断用途仍然保留 —— 池满时 `lv_label_set_text` 是**静默失败**：对象照建、
 * 圆角矩形照画，只是文本没上去。屏上表现为「框都在、一个字也没有」，极易被
 * 误判成字库缺字或字体没加载。两者症状像但成因完全不同：
 *   字库缺字 → 字形缺失/方块，布局里的其它文字正常；
 *   池满     → 所有 label 一起空，连按钮上的单个数字都没有。
 * 这行日志负责把两者当场分开。
 */
static void log_mem(const char *why)
{
    char buf[160];
    display_mem_report(buf, sizeof(buf));
    APP_LOGI(TAG, "lvgl_heap", "why=%s %s", why, buf);

    /* 字库自检：只查字形描述（cmap 能不能找到这个字、盒子尺寸是否非 0）。
     *
     * **不要**在这里调 lv_font_get_glyph_bitmap：LVGL 9.6 的签名要求传入可写的
     * lv_draw_buf_t 作为解码目标，传 NULL 会立刻 Load access fault（实测崩在
     * 9.6 上，表现为开机重启循环）。位图能不能解出来，用眼睛看屏最直接。
     *
     * 这条日志的用途是区分「cmap 找不到字」（box=0，属于字库缺字）与
     * 「字有、但画不出来」（box 正常，属于渲染/配置）。 */
    lv_font_glyph_dsc_t gd;
    lv_memzero(&gd, sizeof(gd));
    const bool ok_dsc = lv_font_get_glyph_dsc(&ui_font_28, &gd, '1', 0);
    APP_LOGI(TAG, "font_probe", "glyph='1' dsc=%d box=%dx%d compressed=%d",
             (int)ok_dsc, (int)gd.box_w, (int)gd.box_h,
#if LV_USE_FONT_COMPRESSED
             1
#else
             0
#endif
    );
}

app_err_t display_init(void)
{
    memset(&s_env, 0, sizeof(s_env));
    memset(&s_last, 0, sizeof(s_last));
    memset(s_last_title, 0, sizeof(s_last_title));
    memset(s_last_text, 0, sizeof(s_last_text));
    memset(s_last_asset, 0, sizeof(s_last_asset));
    s_has_last = false;
    s_last_asset_revision = 0U;
    photo_retry_reset(&s_photo_retry);
    s_env.led_enabled = true;
    s_new_photo_hint = false;
    (void)app_event_subscribe(EV_NEW_PHOTO_HINT, on_new_photo_hint, NULL);
    night_policy_init(&s_night);
    s_lux = -1.0f;

#if !CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
    /* 板级设备表没生成时连头文件都不在，如实报告而不是假装就绪 */
    APP_LOGW(TAG, "not_configured", "hint=idf.py gen-bmgr-config -b esp32_s31_korvo1");
    return APP_ERR_NOT_SUPPORTED;
#else
    const esp_err_t derr = esp_board_device_init(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD);
    if (derr != ESP_OK) {
        APP_LOGW(TAG, "panel_init_fail", "err=%d", (int)derr);
        return APP_ERR_NOT_SUPPORTED;
    }

    dev_display_lcd_handles_t *h = NULL;
    if (esp_board_device_get_handle(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&h) != ESP_OK ||
        h == NULL || h->panel_handle == NULL) {
        APP_LOGW(TAG, "panel_handle_fail", "stage=handle");
        return APP_ERR_NOT_SUPPORTED;
    }

    /* 尺寸与旋转取自 BSP 配置，不硬编码：换屏时这里跟着走，不用改代码 */
    dev_display_lcd_config_t *cfg = NULL;
    if (esp_board_device_get_config(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&cfg) != ESP_OK ||
        cfg == NULL || cfg->lcd_width == 0 || cfg->lcd_height == 0) {
        APP_LOGW(TAG, "panel_cfg_fail", "stage=config");
        return APP_ERR_NOT_SUPPORTED;
    }
    s_panel = h->panel_handle;
    s_w = cfg->lcd_width;
    s_h = cfg->lcd_height;
    s_fb_count = (int)cfg->sub_cfg.rgb.panel_config.num_fbs;

    /* ---- LVGL 端口：任务参数来自冻结表，代码里不出现核/优先级魔数 ---- */
    const app_task_desc_t *d = app_task_desc(APP_TASK_DISPLAY);
    if (d == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    lvgl_port_cfg_t pcfg = ESP_LVGL_PORT_INIT_CONFIG();
    pcfg.task_priority = (int)d->prio;
    pcfg.task_stack = (int)d->stack_bytes;
    pcfg.task_affinity = (int)d->core;
    pcfg.task_max_sleep_ms = DISP_TICK_MS;
    const esp_err_t lerr = lvgl_port_init(&pcfg);
    if (lerr != ESP_OK) {
        APP_LOGE(TAG, "lvgl_init_fail", "err=%d", (int)lerr);
        return APP_ERR_LVGL;
    }

    /* ---- 显示：LVGL 标准 flush 路径（draw buffer 由 port 自分配、放 PSRAM）----
     * 曾用 direct_mode + avoid_tearing 想整帧零拷贝切 fb，但本板上 flush 卡在等
     * vsync 信号量、屏幕停初始黑帧（详见下方 flags 处注释），故退回标准路径。
     * 面板级 num_fbs=2（board_amend/display_double_fb.yaml）仍保留。 */
    lvgl_port_display_cfg_t dc;
    memset(&dc, 0, sizeof(dc));
    dc.panel_handle = s_panel;
    dc.hres = s_w;
    dc.vres = s_h;
    dc.buffer_size = (uint32_t)s_w * s_h;
    dc.color_format = LV_COLOR_FORMAT_RGB565;
    dc.rotation.swap_xy = cfg->swap_xy;
    dc.rotation.mirror_x = cfg->mirror_x;
    dc.rotation.mirror_y = cfg->mirror_y;
    /* 不用 direct_mode + avoid_tearing 组合：本板上 flush 提交整帧后卡在等 vsync
     * 信号量（trans_sem），屏幕停在初始黑帧 —— 有背光、日志在画、肉眼全黑。
     * 改走 lvgl_port 标准路径：LVGL 自分配 draw buffer，flush 用 draw_bitmap 复制脏区，
     * 不依赖 vsync 回调。s_fb_count 仍由 BSP 的 num_fbs=2 提供面板级双缓冲。 */
    dc.flags.direct_mode = 0;
    /* 标准路径要自分配整屏 draw buffer（≈768KB），内部 RAM 只剩 ~120KB，
     * 必须放 PSRAM（S31 八线 PSRAM 支持 LCD DMA），否则分配失败。 */
    dc.flags.buff_spiram = 1;

    lvgl_port_display_rgb_cfg_t rc;
    memset(&rc, 0, sizeof(rc));
    rc.flags.avoid_tearing = 0;

    s_disp = lvgl_port_add_disp_rgb(&dc, &rc);
    if (s_disp == NULL) {
        APP_LOGE(TAG, "disp_add_fail", "fbs=%d", s_fb_count);
        return APP_ERR_LVGL;
    }

    if (!lvgl_port_lock(0)) {
        return APP_ERR_LVGL;
    }
    display_ui_create();
    lv_timer_create(ui_timer_cb, DISP_TICK_MS, NULL);
    lv_timer_create(power_timer_cb, 1000U, NULL);
    lvgl_port_unlock();

    APP_LOGI(TAG, "panel_ready", "w=%u h=%u fbs=%d tearing_mode=%d task=%s",
             (unsigned)s_w, (unsigned)s_h, s_fb_count, (int)rc.flags.avoid_tearing, d->name);

    /* 面板已就绪：此刻才允许 disp_policy 点亮背光（首帧画完由 tick 置 first_frame） */
    s_env.panel_ready = true;
    display_tick();
    log_mem("boot");
    return APP_OK;
#endif
}

void display_tick(void)
{
    ui_model_snapshot_t snap;
    app_state_t         st;
    memset(&snap, 0, sizeof(snap));
    memset(&st, 0, sizeof(st));

    /* 任何一个快照拿不到就保持上一帧：此时清屏会让用户看到闪一下的黑 */
    if (ui_model_snapshot(&snap) != APP_OK) {
        return;
    }
    if (app_state_get(&st) != APP_OK) {
        return;
    }
    const uint32_t now_ms = app_core_uptime_ms();

    /* 挑选态超时：本函数是系统里唯一的周期节拍（30fps），闲置回收只能挂在这里。
     * 放在读环境之前 —— 本帧要画的是「超时退出之后」的样子。
     * 超时本身由 app_cand 打 select_idle_off，本帧随后的 why=change 就是它的结果。 */
    (void)app_cand_select_poll();

    /* 页码每帧现读：翻页本身不发事件（它只是渲染态），
     * 快照里也没地方放它 —— 读了才知道这一帧和上一帧是不是同一页。 */
    s_env.cand_page = app_cand_page();
    /* 选择态同理：它是「用户此刻在挑还是在看」，属于渲染输入而非业务数据，
     * 所以不进快照、每帧现读。 */
    s_env.cand_selecting = app_cand_selecting();

    /* A04 提示仲裁：常态出角标并消费；操作中/免打扰只缓存、不切场景。
     * 输入全部现读现算，没有第二份「提示状态」需要同步。 */
    uint8_t hour = 0U;
    s_env.hint_quiet = app_core_local_hour(&hour) &&
                       display_config_in_quiet(display_config_snapshot(), hour, 0U);
    s_env.hint_busy = (st.scene == (uint8_t)SCENE_PAIR ||
                       st.scene == (uint8_t)SCENE_OTA ||
                       st.scene == (uint8_t)SCENE_CONFIRM_UNBIND ||
                       st.scene == (uint8_t)SCENE_LISTENING ||
                       st.scene == (uint8_t)SCENE_VOICE_RECORDING ||
                       st.scene == (uint8_t)SCENE_THINKING);
    bool hint_keep = false;
    const disp_hint_t hint =
        disp_hint_plan(s_env.hint_busy, s_env.hint_quiet, &hint_keep);
    s_env.new_photo_hint = (s_new_photo_hint && hint == DISP_HINT_BADGE);
    if (!hint_keep) {
        s_new_photo_hint = false; /* 常态已消费，避免角标永久挂屏 */
    }

    /* 可变：未绑定时要把默认图按 READY 交给 apply_photo，只改本帧局部计划。 */
    disp_frame_t f = disp_policy_resolve(&snap, &st, &s_env);
    if ((f.badges & DISP_BADGE_NET_ON) != 0 &&
        !app_wifi_connected_badge_visible(&st, esp_timer_get_time())) {
        f.badges &= (uint8_t)~DISP_BADGE_NET_ON;
    }

    /*
     * 未绑定的初始化画面：用预置雪景照片铺满屏幕，替代黑屏 / 「照片正在加载」占位。
     * 强制引导页（配网 / 输入配对码）优先，角标与二维码页完全不受影响；
     * 已绑定后按原逻辑显示用户照片，解绑恢复未绑定态时自然回到默认图。
     */
    const bool default_photo_on =
        (!st.paired &&
         st.scene != (uint8_t)SCENE_NET_CONFIG &&
         st.scene != (uint8_t)SCENE_PAIR &&
         f.main == DISP_MAIN_PHOTO);

    const bool same_frame = s_has_last && disp_frame_equal(&f, &s_last);
    const bool same_text = (strncmp(s_last_title, snap.title, sizeof(s_last_title)) == 0) &&
                           (strncmp(s_last_text, snap.text, sizeof(s_last_text)) == 0);
    const bool same_asset = (strncmp(s_last_asset, snap.asset_id, sizeof(s_last_asset)) == 0);
    const bool same_asset_revision = (s_last_asset_revision == st.cur_asset_revision);

    /* 缩略图是**后到的**：检索结果先到、帧先画（空卡片），L2 再由 photo 域
     * 一张张取下来。只按帧差异判断的话，那些格子永远是空的 —— 帧里没有任何
     * 字段会因为「某格多了张图」而变化。 */
    const bool thumbs_due = f.show_strip && photo_view_thumb_due();

    /* 瞬时加载失败后到了重试时刻：绕过节流提前返回，否则 READY 无像素会永远停在
     * 「照片无法显示」（失败那拍没有渲染新帧，帧却已记进 s_last，靠这个标志唤醒）。 */
    const bool photo_retry_due = photo_retry_is_due(&s_photo_retry, now_ms);
    if (same_frame && same_text && same_asset && same_asset_revision && !thumbs_due &&
        !photo_retry_due) {
        return; /* 30fps 循环里绝大多数时候什么都不用做 */
    }

    s_last = f;
    s_has_last = true;
    memcpy(s_last_title, snap.title, sizeof(s_last_title));
    memcpy(s_last_text, snap.text, sizeof(s_last_text));
    memcpy(s_last_asset, snap.asset_id, sizeof(s_last_asset));
    s_last_asset_revision = st.cur_asset_revision;
    if (!same_frame) {
        log_frame("change", &f);
    } else if (!same_text || !same_asset) {
        log_frame("text", &f);
    } else {
        log_frame("pixels", &f); /* 只有缩略图补齐：文字与计划都没变 */
    }

    if (!s_env.panel_ready) {
        return; /* 没屏也把计划算出来：日志与自检能看到「此刻该画什么」 */
    }

    /* 像素在**锁外**准备：读 SD + 解码是百毫秒级，锁着 LVGL 会让渲染停摆、
     * 触摸跟着迟滞。同一 asset 的重复调用是廉价缓存命中，不会重复解码。 */
    photo_view_t thumbs[PV_STRIP_MAX];
    photo_view_t main_px; /* 必须在函数作用域：set.photo 会指向它并活到加锁之后 */
    photo_view_t pair_px[2]; /* A09：两张既有 L1；任一解码失败就整对回退单张 */
    photo_set_t  set;
    bool main_decode_failed = false;
    memset(&set, 0, sizeof(set));
    memset(thumbs, 0, sizeof(thumbs));
    memset(&main_px, 0, sizeof(main_px));
    memset(pair_px, 0, sizeof(pair_px));

    /* V1.9 T35：覆盖页列表从 ui_model 的 PSRAM 表逐条拷进本帧视图；
     * 非 WIFI 场景不拷（480B 没必要每帧搬）。 */
    ui_wifi_list_t wifi_list;
    memset(&wifi_list, 0, sizeof(wifi_list));
    if (f.main == DISP_MAIN_WIFI) {
        const uint8_t n = (snap.wifi_count > UI_WIFI_LIST_MAX) ? UI_WIFI_LIST_MAX : snap.wifi_count;
        for (uint8_t i = 0U; i < n; i++) {
            int8_t rssi = 0;
            if (ui_model_wifi_ap(i, wifi_list.ap[i].ssid, &rssi) == APP_OK) {
                wifi_list.ap[i].rssi = rssi;
                wifi_list.count = (uint8_t)(i + 1U);
            } else {
                break;
            }
        }
    }

    /* A09 竖屏配对：云端 playlist 附带 asset_id 对，设备只按既有 L1 左右拼版。
     * 只有原尺寸能并排放下时才跳过主图解码；否则仍准备单图回退。 */
    bool pair_ready = false;
    if (!default_photo_on && f.photo == DISP_PHOTO_READY && snap.asset_id[0] != '\0') {
        char peer[UI_MODEL_ASSET_MAX];
        if (display_config_pair_for(display_config_snapshot(), snap.asset_id,
                                    peer, sizeof(peer)) &&
            photo_view_load_pair(snap.asset_id, peer, pair_px) == APP_OK) {
            const disp_pair_layout_t pair_layout =
                disp_pair_layout(s_w, s_h, pair_px[0].w, pair_px[0].h,
                                 pair_px[1].w, pair_px[1].h);
            if (pair_layout.pair) {
                set.pair = pair_px;
                pair_ready = true;
            }
        }
    }

    if (!default_photo_on && f.photo == DISP_PHOTO_READY && snap.asset_id[0] != '\0') {
        if (!pair_ready) {
            const app_err_t derr = photo_view_load(snap.asset_id, &main_px);
            if (derr == APP_OK) {
                set.photo = &main_px;
                photo_retry_reset(&s_photo_retry);
            } else {
                APP_LOGW(TAG, "photo_unavailable", "asset=%.8s err=%d", snap.asset_id, (int)derr);
                if (photo_retry_on_fail(&s_photo_retry, (int)derr, now_ms)) {
                    /* 瞬时失败（SD 读扇区 DMA 分配不到 / PSRAM 暂缺 / 文件暂时不可读）：
                     * 不画「照片无法显示」，也不覆盖上一帧 —— 保持原画面，到点再来。
                     * 真机 2026-12-17：回到照片页的那一帧 sdmmc allocate_dma_buf OOM
                     * → cfs_read err=-103 → 旧实现把屏永久钉在「照片无法显示」。 */
                    photo_view_reset();
                    return;
                }
                /* 解码失败（图本身坏）或重试用尽：走终态「照片无法显示」 */
                main_decode_failed = true;
            }
        }
    } else {
        /* 没有照片 / 还在下载：忘掉当前 asset。下次同一张回来时会重新解一次，
         * 但这正是「缓存被淘汰后又能显示」所必需的。 */
        photo_view_reset();
        photo_retry_reset(&s_photo_retry);
    }

    /*
     * 未绑定默认图走与用户照片完全相同的 photo_set_t → apply_photo 路径：
     * 不新建绘制函数、不绕过 bind_image 的指针缓存，也不触发渲染回执
     * （没有真实 asset_id，ack 会把「默认图」误当成某张用户照片已上屏）。
     */
    photo_view_t default_px;
    memset(&default_px, 0, sizeof(default_px));
    if (default_photo_on) {
        const lv_img_dsc_t *img = default_photo_image();
        if (img != NULL && img->data != NULL && img->header.w > 0U && img->header.h > 0U) {
            default_px.pixels = img->data;
            default_px.w = img->header.w;
            default_px.h = img->header.h;
            set.photo = &default_px;
            f.photo = DISP_PHOTO_READY;
        }
    }

    /* 候选条的缩略图：只有本页可见的那几格值得解（翻页后再解下一页）。
     * 缺图的格子会画成空卡片，不影响点选 —— 命中判据只用几何，不看像素。 */
    if (f.show_strip) {
        const cand_strip_t cs = cand_strip_layout(f.cand_count, f.strip_page, s_w, s_h);
        for (int i = 0; i < (int)cs.per_page && i < PV_STRIP_MAX; i++) {
            char            id[UI_MODEL_ASSET_MAX];
            const app_err_t aerr = app_cand_at((uint8_t)(f.strip_page * CAND_PER_PAGE + i), id,
                                               sizeof(id));
            if (aerr != APP_OK) {
                continue;
            }
            const app_err_t terr = photo_view_thumb(id, &thumbs[i]);
            if (terr == APP_ERR_NOT_CACHED) {
                /* 「还没下下来」是常态：photo 域正在一张张预取 L2。
                 * 这条不能按 W 记，否则每轮检索都会刷出一片假故障 */
                APP_LOGD(TAG, "thumb_wait", "slot=%d asset=%.8s", i, id);
            } else if (terr != APP_OK) {
                APP_LOGW(TAG, "thumb_broken", "slot=%d asset=%.8s err=%d", i, id, (int)terr);
            }
        }
        set.thumbs = thumbs;
    }

    /* 锁：本函数既被 LVGL 定时器调（已持锁，递归锁可重入），也被 display_show_scene
     * 从别的任务调。统一在这里加锁，两条路径都不会在改控件时被渲染抢占。 */
    if (!lvgl_port_lock(200)) {
        APP_LOGW(TAG, "lock_timeout", "stage=tick");
        s_has_last = false;
        return;
    }
    display_ui_apply(&f, snap.title, snap.text, &set, &wifi_list);
    lvgl_port_unlock();

    if (!default_photo_on && f.photo == DISP_PHOTO_READY && snap.asset_id[0] != '\0' &&
        strcmp(snap.asset_id, st.cur_asset_id) == 0) {
        const bool pair_rendered = pair_ready && pair_px[0].pixels != NULL &&
                                   pair_px[1].pixels != NULL;
        const bool rendered = pair_rendered || (set.photo != NULL && set.photo->pixels != NULL);
        if (rendered || main_decode_failed) {
            post_photo_render_result(st.cur_asset_revision, rendered);
        }
    }
    if (main_decode_failed) {
        photo_view_reset();
    }

    /*
     * 首帧画完才允许点亮背光（削上电峰值、避免花屏）。
     * 置位后下一帧解析出的 backlight 变成 true，正好触发一次差异重绘去点灯 ——
     * 这个自举是刻意的：不在这里直接点，保证背光状态永远是计划的函数。
     */
    s_env.first_frame = true;
}

app_err_t display_frame_now(disp_frame_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    if (!s_has_last) {
        return APP_ERR_INVALID_STATE; /* 还没 tick 过：没有计划，不等于"全黑" */
    }
    *out = s_last;
    return APP_OK;
}

/* 场景切换本身只是状态迁移，不依赖面板：面板未就绪时也记录，供上电后补渲染。
 * 必须走 ui_model 的入口 —— 渲染读的是它的快照，只改 app_state.scene 等于没切。 */
app_err_t display_show_scene(app_scene_id_t scene)
{
    const app_err_t err = ui_model_set_scene(scene);
    APP_LOGI(TAG, "scene", "id=%d err=%d", (int)scene, (int)err);
    display_tick();
    return err;
}

/*
 * 状态图标 + 文字。运行期标题/正文的唯一来源是 ui_model（事件语义映射），
 * 这里只服务于「没有事件可依」的直连提示（自检页）。刻意不进渲染计划，
 * 否则同一行字有两个写者，迟早对不上。
 */
app_err_t display_set_status(app_status_icon_t icon, const char *text)
{
    APP_LOGI(TAG, "status", "icon=%d text=%s", (int)icon, (text != NULL) ? text : "-");
    return APP_OK;
}

app_err_t display_set_led_enabled(bool enabled)
{
    s_env.led_enabled = enabled;
    APP_LOGI(TAG, "led", "enabled=%d", (int)enabled);
    /* 立即重算一次：关灯要马上生效，不该等到下一个事件把画面刷新 */
    display_tick();
    return APP_OK;
}

void display_mem_report(char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return;
    }
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);

    /* 口径变了，注释必须跟着改，否则下一个人会拿 old total=65536 的印象读这条日志。
     *
     * 2026-12-10 起 LVGL 对象堆走 custom 分配器落 PSRAM（lv_mem_psram.c），所以这里
     * 报的是 **PSRAM 全局余量**：LVGL 与照片缓存、voice_rec、AFE 的 MORE_PSRAM 块
     * 共用同一个堆，**不存在「LVGL 独占用量」**。total 因此是 16MB 量级，按字节打
     * 会撑爆 160 字节缓冲，统一折算成 KB。
     *
     * `max_used` 在 custom 分配器下无法给出（free 时拿不到块大小），**故意不输出**：
     * 留一个恒为 0 的字段，比不输出更容易被误读成「峰值从来没超过 0」。 */
    snprintf(out, cap,
             "heap=psram total=%uK free=%uK largest=%uK frag=%u%% blocks=%u",
             (unsigned)(mon.total_size / 1024U), (unsigned)(mon.free_size / 1024U),
             (unsigned)(mon.free_biggest_size / 1024U), (unsigned)mon.frag_pct,
             (unsigned)mon.used_cnt);
}
