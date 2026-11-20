/**
 * app_display_ui.c — 把 disp_frame_t 落到 LVGL 控件
 *
 * 布局原则（技术方案 §4.3）：
 *   1. 层次固定、控件预建。运行时只做显隐与改字，**不 create/delete** ——
 *      每帧建对象会让 LVGL 的堆在 PSRAM 里反复抖动，而且删除时机与 flush 交错时容易踩到野指针。
 *   2. 状态完备载体是「图标 + 大字」。角标只做补充，灯关掉、角标不看，主区域仍能读懂。
 *   3. 照片未就绪必须画占位而不是留黑：全黑会被当成死机（disp_policy 的 LOADING/NONE 三态就是为此）。
 *
 * 字库是 lv_font_conv 按项目实际文案裁的子集（fonts/README.md），缺字会显示成方块 ——
 * 新增界面文案必须同步重生成字库，这是唯一容易漏的一步。
 */
#include "app_display_ui.h"

#include <stdio.h>
#include <string.h>

#include "cand_layout.h"   /* 候选条几何：与 touch 命中共用同一份算式 */
#include "keypad.h"        /* 配对键盘几何：同上，画与判必须同一个函数 */
#include "ui_geom.h"       /* 麦克风角标 / 顶部横条几何：同上，与 touch 命中同源 */
#include "lvgl.h"

LV_FONT_DECLARE(ui_font_20);
LV_FONT_DECLARE(ui_font_28);
LV_FONT_DECLARE(ui_font_48);

/* Wi-Fi 状态图标：白=联网 / 灰=断网。图片不依赖字库，避开中文 label 排版坑。 */
LV_IMAGE_DECLARE(wifi_icon_on);
LV_IMAGE_DECLARE(wifi_icon_off);

#define SCR_W          800
#define SCR_H          480

#define COL_BG         0x000000
#define COL_SURFACE    0x141414  /* 照片区占位底 */
#define COL_CARD       0x1C1C1E  /* 候选块 / 按键 */
#define COL_LINE       0x3A3A3C
#define COL_TEXT       0xFFFFFF
#define COL_TEXT_DIM   0x8E8E93

#define TEXTBAR_H      64
#define TEXTBAR_Y      (SCR_H - TEXTBAR_H)

/**
 * 候选条的格位**不由本文件决定**：几何来自 app_core/cand_layout.h 的 cand_strip_layout()，
 * touch 命中用的是同一个函数。这里只负责按它给的位置把块摆上去。
 *
 * 曾经的写法是「96×64 的块 + flex 居中 + 10px 间距」，看着更像卡片，但和
 * cand_strip_layout 的 160×96 整格完全对不上 —— 画在 x=250 的块，命中却按 x=160 那格算。
 * 这类错位在没接触摸时什么都看不出来，一上手就是「点第 3 张出来第 2 张」。
 */
#define STRIP_MAX      CAND_PER_PAGE /* 一页几格就是几个对象，不用给富余：翻页复用同一批 */

/* 可见卡片与命中格**完全重合**（160×96，正好是 L2 缩略图的 5:3）：所见即所点。
 * 不做内缩，否则「看起来的格子」比「点得到的格子」小一圈，边上点空就是谜。 */

/* 配对页的码格与键盘**同样**不由本文件决定：几何来自 app_core/keypad.h。
 * 这里是第二处、也是最后一处「画一遍再判一遍」的隐患 —— 原来的 88×56 键位
 * 与 keypad_layout 的 248×79 差着一倍多，接上触摸点 1 会出 4。 */
#define PAIR_CELLS     KP_CODE_LEN

static lv_obj_t *s_center;      /* BOOT / IDLE / NOTICE 共用 */
static lv_obj_t *s_center_icon;
static lv_obj_t *s_center_title;
static lv_obj_t *s_center_text;

static lv_obj_t *s_photo;
static lv_obj_t *s_photo_img;      /* 解码后的像素：由 photo_view 提供缓冲，这里只持描述符 */
static lv_obj_t *s_photo_loading;
static lv_obj_t *s_photo_textbar;
static lv_obj_t *s_photo_text;
static lv_obj_t *s_strip;
static lv_obj_t *s_strip_slot[STRIP_MAX];
static lv_obj_t *s_strip_img[STRIP_MAX];   /* 每格的缩略图（160×96，与格子 1:1） */
static lv_image_dsc_t s_strip_dsc[STRIP_MAX];
static const void *s_strip_data[STRIP_MAX]; /* 该格当前绑的是哪块像素 */
static lv_obj_t *s_strip_label;

static lv_obj_t *s_ota;
static lv_obj_t *s_arc;
static lv_obj_t *s_ota_pct;
static lv_obj_t *s_ota_text;

static lv_obj_t *s_pair;
static lv_obj_t *s_pair_title;
static lv_obj_t *s_pair_cell[PAIR_CELLS];
static lv_obj_t *s_pair_key[KP_KEY_COUNT]; /* 按 keypad_layout 出来的 12 个键位 */

static lv_obj_t *s_badge_net;
/* 角标里的「网」字 label：联网白 / 断网灰（见 apply 末尾）。
 * 这里原本是图标版 s_badge_net_img（联网白 / 断网灰的 Wi-Fi 图），改成文字角标后
 * 那个变量已无人使用；留着它就是一条 -Wunused-variable，所以整条删除。 */
static lv_obj_t *s_badge_net_label;
/** 麦克风角标：**同时是触摸目标**，位置来自 ui_geom.h（与 app_touch 同一份几何）。
 *  文字用单字母 "M" 而不是"麦克风"：64px 见方的格子里放不下四个字，
 *  而"这句话到底什么意思"由旁边的横条（DISP_STR_MUTE）负责说清。 */
static lv_obj_t *s_badge_mute;
/** 降级角标（结果可能不准）。只在「真有一张照片在屏上」时出现 */
static lv_obj_t *s_badge_degraded;
/** 顶部常驻横条（静音 / 麦克风故障）。**屏上唯一能解释「为什么喊它没反应」的东西** */
static lv_obj_t *s_strip_hint;
static lv_obj_t *s_strip_hint_label;

/* 角标尺寸。麦克风角标用 ui_geom.h 的 UI_MIC_BADGE_SIZE，另两个是本文件自己的
 * 排版量（它们不是触摸目标，所以不需要与 touch 共享）。 */
#define BADGE_NET_W  52
#define BADGE_NET_H  48
#define BADGE_DEG_W 140
#define BADGE_DEG_H  32

/* 缓存上一次的文案：lv_label_set_text 会触发重排，每帧无脑设置等于每帧全屏重排 */
static char s_cur_title[96];
static char s_cur_text[128];
/* 占位文案单独一份缓存：s_cur_text 是照片底部文字条的，两者不能互相覆盖 */
static char s_cur_ph[24];

/**
 * 图像描述符。**必须是静态的**：lv_image_set_src 只存指针，LVGL 在之后任意一帧
 * （包括 flush 回调里）都可能回头读 header 与 data。放栈上会在函数返回后变成野指针，
 * 表现为「上一张图偶尔花屏」，极难复现。
 */
static lv_image_dsc_t s_dsc;
static const void     *s_dsc_data; /* 当前 dsc 指向哪块像素，用来跳过重复 set_src */

static void show(lv_obj_t *o, bool v)
{
    if (o == NULL) {
        return;
    }
    lv_obj_set_hidden(o, !v);
}

static void plain(lv_obj_t *o, lv_color_t bg, lv_opa_t opa)
{
    lv_obj_set_style_bg_color(o, bg, 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_scrollable(o, false);
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, SCR_W - 96);
    return l;
}

static void set_text_if_changed(lv_obj_t *label, const char *txt, char *cache, size_t cap)
{
    const char *want = (txt != NULL) ? txt : "";
    if (strncmp(cache, want, cap - 1) == 0) {
        return;
    }
    snprintf(cache, cap, "%s", want);
    lv_label_set_text(label, want);
}

/* ------------------------------------------------------------------ 建树 */

static void build_center(lv_obj_t *scr)
{
    s_center = lv_obj_create(scr);
    lv_obj_set_size(s_center, SCR_W, SCR_H);
    plain(s_center, lv_color_hex(COL_BG), LV_OPA_COVER);
    lv_obj_set_flex_flow(s_center, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_center, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_center, 28, 0);

    s_center_icon = make_label(s_center, &ui_font_48, lv_color_hex(COL_TEXT_DIM));
    s_center_title = make_label(s_center, &ui_font_48, lv_color_hex(COL_TEXT));
    s_center_text = make_label(s_center, &ui_font_28, lv_color_hex(COL_TEXT_DIM));
}

static void build_photo(lv_obj_t *scr)
{
    s_photo = lv_obj_create(scr);
    lv_obj_set_size(s_photo, SCR_W, SCR_H);
    plain(s_photo, lv_color_hex(COL_SURFACE), LV_OPA_COVER);

    /* 照片像素：L1 是 800x480，与屏幕 1:1，居中即可，不做缩放
     * （缩放交给手机侧的三层派生，屏上再算一次只会既慢又糊）。
     * 建在最底层：文字条与候选条叠在它上面。 */
    s_photo_img = lv_image_create(s_photo);
    lv_obj_align(s_photo_img, LV_ALIGN_CENTER, 0, 0);
    show(s_photo_img, false);

    /* 占位：LOADING（还没到）与「无法显示」（解不出来）共用这个 label，文案不同。
     * 全黑会被当成死机，所以任何情况下这里都必须有字。 */
    s_photo_loading = make_label(s_photo, &ui_font_28, lv_color_hex(COL_TEXT_DIM));
    lv_label_set_text(s_photo_loading, "照片正在加载");
    lv_obj_align(s_photo_loading, LV_ALIGN_CENTER, 0, 0);

    s_photo_textbar = lv_obj_create(s_photo);
    lv_obj_set_size(s_photo_textbar, SCR_W, TEXTBAR_H);
    lv_obj_set_pos(s_photo_textbar, 0, TEXTBAR_Y);
    plain(s_photo_textbar, lv_color_hex(COL_BG), LV_OPA_70);
    s_photo_text = make_label(s_photo_textbar, &ui_font_20, lv_color_hex(COL_TEXT));
    lv_obj_align(s_photo_text, LV_ALIGN_CENTER, 0, 0);

    /* 条带容器：整屏透明，格位子对象用 cand_strip_layout 的**绝对坐标**摆进来。
     * 不做 flex 居中 —— 那样位置由 LVGL 排版决定，命中却由 cand_layout 的算式决定，
     * 两套坐标系必然对不上。 */
    s_strip = lv_obj_create(s_photo);
    lv_obj_set_size(s_strip, SCR_W, SCR_H);
    lv_obj_set_pos(s_strip, 0, 0);
    plain(s_strip, lv_color_hex(COL_BG), LV_OPA_TRANSP);

    for (int i = 0; i < STRIP_MAX; i++) {
        s_strip_slot[i] = lv_obj_create(s_strip);
        lv_obj_set_style_bg_color(s_strip_slot[i], lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(s_strip_slot[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(s_strip_slot[i], lv_color_hex(COL_LINE), 0);
        lv_obj_set_style_border_width(s_strip_slot[i], 1, 0);
        lv_obj_set_style_radius(s_strip_slot[i], 0, 0);
        lv_obj_set_style_pad_all(s_strip_slot[i], 0, 0);
        /* 不可点不可滚：手势归 touch_policy 判，别让 LVGL 把滑动吃成滚动 */
        lv_obj_set_scrollable(s_strip_slot[i], false);
        lv_obj_set_clickable(s_strip_slot[i], false);
        /* 缩略图：解码时就按 160×96 出像素（整数 1/2 降采样），所以这里 1:1 贴合，
         * 不再让 LVGL 缩放 —— 缩放既糊又多一次逐像素计算 */
        s_strip_img[i] = lv_image_create(s_strip_slot[i]);
        lv_obj_set_pos(s_strip_img[i], 0, 0);
        show(s_strip_img[i], false);
        show(s_strip_slot[i], false);
    }
    /* 页码：候选条上只有位置没有图时，页码是唯一能告诉用户「还有更多」的东西 */
    s_strip_label = make_label(s_photo, &ui_font_20, lv_color_hex(COL_TEXT_DIM));
    lv_obj_align(s_strip_label, LV_ALIGN_TOP_MID, 0, 12);

    show(s_photo, false);
}

static void build_ota(lv_obj_t *scr)
{
    s_ota = lv_obj_create(scr);
    lv_obj_set_size(s_ota, SCR_W, SCR_H);
    plain(s_ota, lv_color_hex(COL_BG), LV_OPA_COVER);

    s_arc = lv_arc_create(s_ota);
    lv_obj_set_size(s_arc, 220, 220);
    lv_obj_align(s_arc, LV_ALIGN_TOP_MID, 0, 60);
    lv_arc_set_range(s_arc, 0, 100);
    lv_arc_set_bg_angles(s_arc, 135, 45);
    lv_arc_set_value(s_arc, 0);
    lv_obj_remove_style(s_arc, NULL, LV_PART_KNOB);   /* 不可点：进度环不是滑块 */
    lv_obj_set_clickable(s_arc, false);
    lv_obj_set_style_arc_width(s_arc, 18, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc, 18, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_TEXT), LV_PART_INDICATOR);

    s_ota_pct = make_label(s_ota, &ui_font_48, lv_color_hex(COL_TEXT));
    lv_obj_align_to(s_ota_pct, s_arc, LV_ALIGN_CENTER, 0, 0);

    s_ota_text = make_label(s_ota, &ui_font_28, lv_color_hex(COL_TEXT_DIM));
    lv_obj_align(s_ota_text, LV_ALIGN_TOP_MID, 0, 320);

    show(s_ota, false);
}

static void build_pair(lv_obj_t *scr)
{
    s_pair = lv_obj_create(scr);
    lv_obj_set_size(s_pair, SCR_W, SCR_H);
    plain(s_pair, lv_color_hex(COL_BG), LV_OPA_COVER);

    s_pair_title = make_label(s_pair, &ui_font_28, lv_color_hex(COL_TEXT));
    lv_obj_align(s_pair_title, LV_ALIGN_TOP_MID, 0, 20);

    /* 6 个格子：已输入的位用实心填充表达，不依赖任何字符（缺字就会变成方块，
     * 而这里恰好是「用户必须看懂还剩几位」的地方）。
     * 位置来自 keypad_code_cell：和命中判定同一套算术。 */
    const keypad_t kp = keypad_layout(SCR_W, SCR_H);
    for (int i = 0; i < PAIR_CELLS; i++) {
        kp_key_t r;
        keypad_code_cell(&kp, (uint8_t)i, &r);
        s_pair_cell[i] = lv_obj_create(s_pair);
        lv_obj_set_pos(s_pair_cell[i], r.x, r.y);
        lv_obj_set_size(s_pair_cell[i], r.w, r.h);
        lv_obj_set_style_radius(s_pair_cell[i], 10, 0);
        lv_obj_set_style_border_color(s_pair_cell[i], lv_color_hex(COL_LINE), 0);
        lv_obj_set_style_border_width(s_pair_cell[i], 2, 0);
        lv_obj_set_style_bg_color(s_pair_cell[i], lv_color_hex(COL_BG), 0);
        lv_obj_set_style_bg_opa(s_pair_cell[i], LV_OPA_COVER, 0);
        lv_obj_set_scrollable(s_pair_cell[i], false);
        lv_obj_set_clickable(s_pair_cell[i], false);
    }

    /* 键盘容器整屏透明；12 个键按 keypad_layout 的**绝对坐标**摆。
     * 不用 flex：flex 由 LVGL 排版决定位置，命中由 keypad_hit 决定，两套坐标系必然分叉。 */
    lv_obj_t *keys_layer = lv_obj_create(s_pair);
    lv_obj_set_size(keys_layer, SCR_W, SCR_H);
    lv_obj_set_pos(keys_layer, 0, 0);
    plain(keys_layer, lv_color_hex(COL_BG), LV_OPA_TRANSP);
    lv_obj_set_clickable(keys_layer, false);

    for (int i = 0; i < KP_KEY_COUNT; i++) {
        const kp_key_t *k = &kp.key[i];
        s_pair_key[i] = lv_obj_create(keys_layer);
        lv_obj_set_pos(s_pair_key[i], k->x, k->y);
        lv_obj_set_size(s_pair_key[i], k->w, k->h);
        lv_obj_set_style_radius(s_pair_key[i], 10, 0);
        lv_obj_set_style_bg_color(s_pair_key[i], lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(s_pair_key[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_pair_key[i], 0, 0);
        lv_obj_set_style_pad_all(s_pair_key[i], 0, 0);
        lv_obj_set_scrollable(s_pair_key[i], false);
        lv_obj_set_clickable(s_pair_key[i], false);   /* 手势归 keypad_hit 判，别让 LVGL 吃掉 */

        if (k->key == KP_KEY_NONE) {
            show(s_pair_key[i], false);   /* 空位：不画按钮，位置本来就没人能点 */
            continue;
        }
        char txt[4];
        if (k->key == KP_KEY_DEL) {
            snprintf(txt, sizeof(txt), "<-");
        } else {
            snprintf(txt, sizeof(txt), "%u", (unsigned)k->key);
        }
        lv_obj_t *t = make_label(s_pair_key[i], &ui_font_28, lv_color_hex(COL_TEXT));
        lv_label_set_text(t, txt);
        lv_obj_align(t, LV_ALIGN_CENTER, 0, 0);
    }

    show(s_pair, false);
}

/**
 * 角标与横条的位置**全部来自 ui_geom.h**。
 *
 * 为什么不能各写一遍：麦克风角标是**触摸目标**，app_touch 用
 * `ui_mic_badge_rect()` 判命中。这里若手写 `TOP_RIGHT, -12, 12` 而那边用算术值，
 * 改了角标尺寸之后就会出现「画在 724、命中按 736」—— 只在真机上、只在角标边缘
 * 被手指点中时才发现。
 *
 * 摆法（800×480）：
 *
 *   ┌───────────────────────────────────────────────┬────┐
 *   │ 麦克风已关闭 · 点右上角开启   (ui_hint_bar)     │ 麦 │ 12..76
 *   ├───────────────────────────────────────────────┴────┤
 *   │                                          [网] 84..132│
 *   │                                 [结果可能不准] 140..172│
 *   │                     照片 / 大字                      │
 *
 * 三个小角标**竖排**在右上角下面，而不是横着排在顶行：顶行整条 700px 是横条的，
 * 横条右边界（屏宽-64-36）与麦克风角标之间只剩 12px 的缝 —— 那里放不下任何东西。
 */
static void place_badges(void)
{
    const cand_rect_t mb = ui_mic_badge_rect(SCR_W, SCR_H);

    lv_obj_set_pos(s_badge_mute, mb.x, mb.y);
    lv_obj_set_size(s_badge_mute, mb.w, mb.h);

    lv_obj_set_pos(s_badge_net,
                   (int32_t)mb.x + ((int32_t)mb.w - BADGE_NET_W) / 2,
                   (int32_t)mb.y + mb.h + UI_EDGE_MARGIN);
    lv_obj_set_size(s_badge_net, BADGE_NET_W, BADGE_NET_H);

    lv_obj_set_pos(s_badge_degraded,
                   SCR_W - UI_EDGE_MARGIN - BADGE_DEG_W,
                   (int32_t)mb.y + mb.h + UI_EDGE_MARGIN + BADGE_NET_H + 8);
    lv_obj_set_size(s_badge_degraded, BADGE_DEG_W, BADGE_DEG_H);

    const cand_rect_t bar = ui_hint_bar_rect(SCR_W, SCR_H);
    lv_obj_set_pos(s_strip_hint, bar.x, bar.y);
    lv_obj_set_size(s_strip_hint, bar.w, bar.h);
    /* 文字宽度 = 横条宽 - 左右各 12px 内边距。不用 make_label：它强制
     * width=SCR_W-96 且 LONG_WRAP，塞进 32px 高的横条后整行看不见
     * （角标那次踩过同样的坑，见 build_badges 的旧注释） */
    if (s_strip_hint_label != NULL) {
        lv_obj_set_width(s_strip_hint_label, (int32_t)bar.w - 2 * UI_EDGE_MARGIN);
        lv_obj_align(s_strip_hint_label, LV_ALIGN_LEFT_MID, UI_EDGE_MARGIN, 0);
    }
}

static void build_badges(lv_obj_t *scr)
{
    s_badge_net = lv_obj_create(scr);
    lv_obj_set_size(s_badge_net, BADGE_NET_W, BADGE_NET_H);
    lv_obj_set_style_bg_color(s_badge_net, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(s_badge_net, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_badge_net, 0, 0);
    lv_obj_set_style_radius(s_badge_net, 8, 0);
    lv_obj_set_style_pad_all(s_badge_net, 0, 0);
    lv_obj_set_scrollable(s_badge_net, false);
    /* 角标要容下 28px「网」字，常驻显示：联网白、断网灰（见 apply 末尾）。
     * 注意：不能用 make_label —— 它强制 width=SCR_W-96=704 且 LONG_WRAP，
     * 塞进小角标后排版异常、整行字看不见（实测两次：只出空方块）。
     * 角标 label 必须独立创建、宽度自适应内容。 */
    s_badge_net_label = lv_label_create(s_badge_net);
    lv_obj_set_style_text_font(s_badge_net_label, &ui_font_28, 0);
    lv_obj_set_style_text_color(s_badge_net_label, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(s_badge_net_label, "网");
    lv_obj_align(s_badge_net_label, LV_ALIGN_CENTER, 0, 0);
    show(s_badge_net, true);

    /* ---- 麦克风角标（触摸目标 64×64，几何由 place_badges 从 ui_geom 取）---- */
    s_badge_mute = lv_obj_create(scr);
    lv_obj_set_size(s_badge_mute, UI_MIC_BADGE_SIZE, UI_MIC_BADGE_SIZE);
    lv_obj_set_style_bg_color(s_badge_mute, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(s_badge_mute, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_badge_mute, 0, 0);
    lv_obj_set_style_radius(s_badge_mute, 12, 0);
    lv_obj_set_style_pad_all(s_badge_mute, 0, 0);
    lv_obj_set_scrollable(s_badge_mute, false);
    /* 角标本身不接收 LVGL 点击：命中判定在 app_touch（ui_rect_hit 半开区间），
     * 与候选条共用"同一次触摸只有一个解释"的规则。开 clickable 会抢走触摸，
     * 而那条路径不经过 touch_policy，也就没有人去判场景（配对页上点角标会静音） */
    lv_obj_set_clickable(s_badge_mute, false);
    lv_obj_t *lm = lv_label_create(s_badge_mute);
    lv_obj_set_style_text_font(lm, &ui_font_28, 0);
    lv_obj_set_style_text_color(lm, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(lm, "M");
    lv_obj_align(lm, LV_ALIGN_CENTER, 0, 0);
    show(s_badge_mute, false);

    /* ---- 降级角标 ---- */
    s_badge_degraded = lv_obj_create(scr);
    lv_obj_set_style_bg_color(s_badge_degraded, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(s_badge_degraded, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_badge_degraded, 0, 0);
    lv_obj_set_style_radius(s_badge_degraded, 8, 0);
    lv_obj_set_style_pad_all(s_badge_degraded, 0, 0);
    lv_obj_set_scrollable(s_badge_degraded, false);
    lv_obj_t *ld = lv_label_create(s_badge_degraded);
    lv_obj_set_style_text_font(ld, &ui_font_20, 0);
    lv_obj_set_style_text_color(ld, lv_color_hex(COL_TEXT_DIM), 0);
    lv_label_set_text(ld, DISP_STR_DEGRADED);
    lv_obj_align(ld, LV_ALIGN_CENTER, 0, 0);
    show(s_badge_degraded, false);

    /* ---- 顶部常驻横条 ---- */
    s_strip_hint = lv_obj_create(scr);
    lv_obj_set_style_bg_color(s_strip_hint, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(s_strip_hint, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_strip_hint, 0, 0);
    lv_obj_set_style_radius(s_strip_hint, 8, 0);
    lv_obj_set_style_pad_all(s_strip_hint, 0, 0);
    lv_obj_set_scrollable(s_strip_hint, false);
    lv_obj_set_clickable(s_strip_hint, false);
    s_strip_hint_label = lv_label_create(s_strip_hint);
    lv_obj_set_style_text_font(s_strip_hint_label, &ui_font_20, 0);
    lv_obj_set_style_text_color(s_strip_hint_label, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(s_strip_hint_label, "");
    show(s_strip_hint, false);

    place_badges();
}

void display_ui_create(void)
{
    lv_obj_t *scr = lv_screen_active();
    plain(scr, lv_color_hex(COL_BG), LV_OPA_COVER);

    build_center(scr);
    build_photo(scr);
    build_ota(scr);
    build_pair(scr);
    build_badges(scr);

    s_cur_title[0] = '\0';
    s_cur_text[0] = '\0';
}

/* ------------------------------------------------------------------ 应用 */

static void apply_center(const disp_frame_t *f, const char *title, const char *text)
{
    const char *icon = "";
    const char *big = title;
    const char *sub = text;

    switch (f->main) {
    case DISP_MAIN_BOOT:
        big = (title != NULL && title[0] != '\0') ? title : "正在启动";
        sub = "";
        break;
    case DISP_MAIN_IDLE:
        big = (title != NULL && title[0] != '\0') ? title : "待机";
        sub = (text != NULL) ? text : "说句话，我帮你找照片";
        break;
    default: /* DISP_MAIN_NOTICE：听 / 查 / 没找到 / 配网 / 故障共用一套布局 */
        big = (title != NULL) ? title : "";
        sub = (text != NULL) ? text : "";
        break;
    }

    lv_label_set_text(s_center_icon, icon);
    set_text_if_changed(s_center_title, big, s_cur_title, sizeof(s_cur_title));
    set_text_if_changed(s_center_text, sub, s_cur_text, sizeof(s_cur_text));
    show(s_center_text, sub[0] != '\0');
    show(s_center, true);
}

/**
 * 把一块像素挂到 lv_image 上。
 *
 * 只在像素指针变化时 set_src：set_src 会让 LVGL 把图整块 invalidate，
 * 每帧调用等于每帧全屏重绘 —— 主图 768KB，30fps 常占 23MB/s PSRAM 带宽，白烧。
 *
 * dsc 必须是**静态/长生命周期**的：lv_image_set_src 只存指针，LVGL 之后任意一帧
 * 都可能回头读 header 与 data。
 */
static void bind_image(lv_obj_t *img, lv_image_dsc_t *dsc, const void **bound,
                       const photo_view_t *px)
{
    if (px == NULL || px->pixels == NULL || px->w == 0 || px->h == 0) {
        return;
    }
    if (*bound == px->pixels) {
        return;
    }
    memset(dsc, 0, sizeof(*dsc));
    dsc->header.magic  = LV_IMAGE_HEADER_MAGIC;
    dsc->header.cf     = LV_COLOR_FORMAT_RGB565;
    dsc->header.w      = px->w;
    dsc->header.h      = px->h;
    dsc->header.stride = (uint32_t)px->w * 2u;
    dsc->data_size     = (uint32_t)px->w * (uint32_t)px->h * 2u;
    dsc->data          = (const uint8_t *)px->pixels;
    lv_image_set_src(img, dsc);
    *bound = px->pixels;
}

static void apply_photo(const disp_frame_t *f, const char *text, const photo_set_t *set)
{
    /* LOADING 与 NONE 的差别在策略层已经分好了，这里只管画：
     * READY 且有像素才收起占位。READY 但没像素 = 解码失败，文案必须区分开 ——
     * 一直显示「正在加载」会让用户以为是网络慢，实际这张永远出不来。 */
    const photo_view_t *main_px = (set != NULL) ? set->photo : NULL;
    const bool ready  = (f->photo == DISP_PHOTO_READY);
    const bool has_px = ready && main_px != NULL && main_px->pixels != NULL;

    if (has_px) {
        bind_image(s_photo_img, &s_dsc, &s_dsc_data, main_px);
    }
    show(s_photo_img, has_px);
    if (!has_px) {
        set_text_if_changed(s_photo_loading, ready ? "照片无法显示" : "照片正在加载",
                            s_cur_ph, sizeof(s_cur_ph));
    }
    show(s_photo_loading, !has_px);

    const bool has_text = (text != NULL && text[0] != '\0');
    if (has_text) {
        set_text_if_changed(s_photo_text, text, s_cur_text, sizeof(s_cur_text));
    }

    show(s_strip, f->show_strip);
    if (f->show_strip) {
        /* 一律向 cand_strip_layout 要几何：touch 命中时用的是同一函数、同一对参数，
         * 于是「画在哪儿」与「点到哪儿」在结构上就不可能差开。 */
        const cand_strip_t s = cand_strip_layout(f->cand_count, f->strip_page, SCR_W, SCR_H);
        for (int i = 0; i < STRIP_MAX; i++) {
            const bool on = (i < (int)s.per_page);
            show(s_strip_slot[i], on);
            if (!on) {
                continue;
            }
            lv_obj_set_pos(s_strip_slot[i], s.cell[i].x, s.cell[i].y);
            lv_obj_set_size(s_strip_slot[i], s.cell[i].w, s.cell[i].h);

            /* 缩略图缺失（还没落 L2 / 解码失败）就留空卡片：
             * 空格子本身就是「这张我拿不到图」的信息，比画错一张好 */
            const photo_view_t *tp =
                (set != NULL && set->thumbs != NULL) ? &set->thumbs[i] : NULL;
            const bool has_thumb = (tp != NULL && tp->pixels != NULL);
            if (has_thumb) {
                bind_image(s_strip_img[i], &s_strip_dsc[i], &s_strip_data[i], tp);
            }
            show(s_strip_img[i], has_thumb);
        }
        /* 页码分母是**页数**，不是张数：5 张 1 页写 "1/5" 会让用户以为翻得到第 5 页 */
        char pg[24];
        snprintf(pg, sizeof(pg), "%u/%u", (unsigned)(s.page + 1U), (unsigned)s.pages);
        lv_label_set_text(s_strip_label, pg);
        show(s_strip_label, true);

        /* 条带占满屏底，文字条让到它上面，别盖住缩略图 */
        lv_obj_set_pos(s_photo_textbar, 0, (int32_t)s.strip_y - TEXTBAR_H);
    } else {
        show(s_strip_label, false);
        lv_obj_set_pos(s_photo_textbar, 0, TEXTBAR_Y);
    }
    show(s_photo_textbar, has_text);
    show(s_photo, true);
}

static void apply_ota(const disp_frame_t *f, const char *text)
{
    lv_arc_set_value(s_arc, (int32_t)f->progress);
    char pct[8];
    snprintf(pct, sizeof(pct), "%u%%", (unsigned)f->progress);
    lv_label_set_text(s_ota_pct, pct);

    const char *sub = (text != NULL && text[0] != '\0') ? text : "正在升级，请勿断电";
    set_text_if_changed(s_ota_text, sub, s_cur_text, sizeof(s_cur_text));
    show(s_ota, true);
}

static void apply_pair(const disp_frame_t *f, const char *title)
{
    const char *t = (title != NULL && title[0] != '\0') ? title : "输入配对码";
    set_text_if_changed(s_pair_title, t, s_cur_title, sizeof(s_cur_title));

    for (int i = 0; i < PAIR_CELLS; i++) {
        const bool filled = (i < (int)f->entry_len);
        lv_obj_set_style_bg_color(s_pair_cell[i],
                                  lv_color_hex(filled ? COL_TEXT : COL_BG), 0);
        lv_obj_set_style_border_color(s_pair_cell[i],
                                      lv_color_hex(filled ? COL_TEXT : COL_LINE), 0);
    }
    /* 键盘置灰：在途 / 冷却 / 已绑定时按键本来就会被 pair_flow 拒绝。
     * 不置灰用户只会以为触屏坏了，而真实原因要等 15s / 60s 才结束。
     * 逐键设置而不是整层改 opa：容器的 opa 是否递归到子对象在 LVGL 版本间变过，
     * 逐键设置没有这个不确定性。 */
    for (int i = 0; i < KP_KEY_COUNT; i++) {
        lv_obj_set_style_opa(s_pair_key[i], f->keypad_enabled ? LV_OPA_COVER : LV_OPA_40, 0);
    }
    show(s_pair, true);
}

void display_ui_apply(const disp_frame_t *f, const char *title, const char *text,
                      const photo_set_t *px)
{
    if (f == NULL) {
        return;
    }

    /* 先全部收起，再按 main 打开一层：漏写一处的后果是「上一页残留」，
     * 而残留比空白更难排查 —— 用户会以为新状态里本来就有那个元素。 */
    show(s_center, false);
    show(s_photo, false);
    show(s_ota, false);
    show(s_pair, false);

    switch (f->main) {
    case DISP_MAIN_PHOTO: apply_photo(f, text, px); break;
    case DISP_MAIN_OTA:   apply_ota(f, text);       break;
    case DISP_MAIN_PAIR:  apply_pair(f, title);     break;
    default:              apply_center(f, title, text); break;
    }

    /* Wi-Fi 状态：常驻小图标。联网白（COL_TEXT），断网灰（COL_TEXT_DIM）。
     * net 角标语义反转过：DISP_BADGE_NET 置位 = 断网，所以置位时反而是灰的。 */
    const bool net_up = (f->badges & DISP_BADGE_NET) == 0;
    lv_obj_set_style_text_color(s_badge_net_label,
                                lv_color_hex(net_up ? COL_TEXT : COL_TEXT_DIM), 0);
    show(s_badge_net_label, true);

    show(s_badge_mute, (f->badges & DISP_BADGE_MUTE) != 0);
    show(s_badge_degraded, (f->badges & DISP_BADGE_DEGRADED) != 0);

    /* 顶部常驻横条。文案由 disp_policy.h 的 DISP_STR_* 唯一决定（PRD §6 #10/#11），
     * 这里只做「三态 → 一句话」的映射，不自己写任何一个字。 */
    const char *hint = NULL;
    switch (f->strip_hint) {
    case DISP_STRIP_MUTE:      hint = DISP_STR_MUTE;      break;
    case DISP_STRIP_MIC_FAULT: hint = DISP_STR_MIC_FAULT; break;
    case DISP_STRIP_NONE:
    default:                   hint = NULL;               break;
    }
    if (hint != NULL) {
        lv_label_set_text(s_strip_hint_label, hint);
        show(s_strip_hint, true);
    } else {
        show(s_strip_hint, false);
    }
}
