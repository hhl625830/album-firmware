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

#include <string.h>

#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "app_core.h"
#include "app_display_ui.h"
#include "app_ui_model.h"
#include "cand_layout.h" /* 候选条几何：决定本页有几格要解缩略图 */
#include "photo_view.h"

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
/* 文字不在 disp_frame_t 里（它只带「有没有字」），但字变了同样得重绘：
 * 例如「正在找照片」→「没有找到照片」只换文案不换布局，光比 frame 会漏掉。 */
static char         s_last_title[UI_MODEL_TITLE_MAX];
static char         s_last_text[UI_MODEL_TEXT_MAX];
/* asset 也必须参与「要不要重绘」的比较：两张照片可能标题/正文完全一样，
 * 只比 frame 会让第二张永远不换像素 —— 屏上一直是第一张。 */
static char         s_last_asset[UI_MODEL_ASSET_MAX];

static void log_frame(const char *why, const disp_frame_t *f)
{
    APP_LOGI(TAG, "frame", "why=%s main=%d photo=%d badges=%u prog=%u entry=%u led=%d bl=%d",
             why, (int)f->main, (int)f->photo, (unsigned)f->badges, (unsigned)f->progress,
             (unsigned)f->entry_len, (int)f->led.on, (int)f->backlight);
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
#endif

app_err_t display_init(void)
{
    memset(&s_env, 0, sizeof(s_env));
    memset(&s_last, 0, sizeof(s_last));
    memset(s_last_title, 0, sizeof(s_last_title));
    memset(s_last_text, 0, sizeof(s_last_text));
    memset(s_last_asset, 0, sizeof(s_last_asset));
    s_has_last = false;
    s_env.led_enabled = true;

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
    lvgl_port_unlock();

    APP_LOGI(TAG, "panel_ready", "w=%u h=%u fbs=%d tearing_mode=%d task=%s",
             (unsigned)s_w, (unsigned)s_h, s_fb_count, (int)rc.flags.avoid_tearing, d->name);

    /* 面板已就绪：此刻才允许 disp_policy 点亮背光（首帧画完由 tick 置 first_frame） */
    s_env.panel_ready = true;
    display_tick();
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

    /* 页码每帧现读：翻页本身不发事件（它只是渲染态），
     * 快照里也没地方放它 —— 读了才知道这一帧和上一帧是不是同一页。 */
    s_env.cand_page = app_cand_page();

    const disp_frame_t f = disp_policy_resolve(&snap, &st, &s_env);
    const bool same_frame = s_has_last && disp_frame_equal(&f, &s_last);
    const bool same_text = (strncmp(s_last_title, snap.title, sizeof(s_last_title)) == 0) &&
                           (strncmp(s_last_text, snap.text, sizeof(s_last_text)) == 0);
    const bool same_asset = (strncmp(s_last_asset, snap.asset_id, sizeof(s_last_asset)) == 0);

    /* 缩略图是**后到的**：检索结果先到、帧先画（空卡片），L2 再由 photo 域
     * 一张张取下来。只按帧差异判断的话，那些格子永远是空的 —— 帧里没有任何
     * 字段会因为「某格多了张图」而变化。 */
    const bool thumbs_due = f.show_strip && photo_view_thumb_due();

    if (same_frame && same_text && same_asset && !thumbs_due) {
        return; /* 30fps 循环里绝大多数时候什么都不用做 */
    }

    s_last = f;
    s_has_last = true;
    memcpy(s_last_title, snap.title, sizeof(s_last_title));
    memcpy(s_last_text, snap.text, sizeof(s_last_text));
    memcpy(s_last_asset, snap.asset_id, sizeof(s_last_asset));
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
    photo_set_t  set;
    memset(&set, 0, sizeof(set));
    memset(thumbs, 0, sizeof(thumbs));
    memset(&main_px, 0, sizeof(main_px));

    if (f.photo == DISP_PHOTO_READY && snap.asset_id[0] != '\0') {
        const app_err_t derr = photo_view_load(snap.asset_id, &main_px);
        if (derr == APP_OK) {
            set.photo = &main_px;
        } else {
            APP_LOGW(TAG, "photo_unavailable", "asset=%.8s err=%d", snap.asset_id, (int)derr);
        }
    } else {
        /* 没有照片 / 还在下载：忘掉当前 asset。下次同一张回来时会重新解一次，
         * 但这正是「缓存被淘汰后又能显示」所必需的。 */
        photo_view_reset();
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
        return;
    }
    display_ui_apply(&f, snap.title, snap.text, &set);
    lvgl_port_unlock();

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
