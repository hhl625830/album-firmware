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
#include "wifi_kbd.h"

#include <stdio.h>
#include <string.h>

#include "cand_layout.h"   /* 候选条几何：与 touch 命中共用同一份算式 */
#include "app_state.h"     /* qr_payload：app_net 唯一写者，屏只回读 */
#include "app_log.h"
#include "keypad.h"        /* 配对键盘几何：同上，画与判必须同一个函数 */
#include "ui_geom.h"       /* 麦克风角标 / 顶部横条几何：同上，与 touch 命中同源 */
/* lvgl.h 在 LV_USE_QRCODE 打开时已包含 widgets/lv_qrcode.h；
 * 控件源码在 lvgl__lvgl，不新增第三方依赖 */
#include "lvgl.h"

LV_FONT_DECLARE(ui_font_20);
LV_FONT_DECLARE(ui_font_28);
LV_FONT_DECLARE(ui_font_48);

#define SCR_W          800
#define SCR_H          480

#define COL_BG         0x000000
#define COL_SURFACE    0x141414  /* 照片区占位底 */
#define COL_CARD       0x1C1C1E  /* 候选块 / 按键 */
#define COL_LINE       0x3A3A3C
#define COL_TEXT       0xFFFFFF
#define COL_TEXT_DIM   0x8E8E93
/* 码格空位的边框。
 *
 * 用 COL_LINE(0x3A3A3C) 在真机照片上几乎看不见：只剩前几格像"格子"，
 * 后几格跟背景糊成一片，用户根本读不出「还差 3 位」。
 * 但它又不能跟"当前待输入格"的白色一样亮 —— 那两格就没有主次了。
 * 0x5E5E62 是这条中间线：看得见框，又不抢当前格。 */
#define COL_LINE_STRONG 0x5E5E62
/* 说明性小字的颜色。COL_TEXT_DIM 在 20 号字上偏灰，照片里那行
 * 「请输入 6 位配对码」几乎读不出来 —— 而它恰恰是失败时唯一的解释来源。 */
#define COL_TEXT_SOFT  0xC7C7CC
/* 确认按钮的暖橙：既区别于「取消」的中性灰，又不像红色那样读成"设备坏了"。
 * 这是本工程唯一一处允许出现彩色的控件 —— 它标的是**不可撤销**。 */
#define COL_WARN       0x8A4B00
#define COL_BTN        0x2C2C2E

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
/* A09 竖屏配对：两张既有 L1 各挂一个 lv_image，位置来自 disp_pair_layout（零缩放） */
static lv_obj_t *s_pair_img[2];
static lv_image_dsc_t s_pair_dsc[2];
static const void *s_pair_bound[2];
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
/** 每个码格里的数字（48 号字）。空位显式设成空串而不是「留着上一次的字」——
 *  否则删一位之后屏上还留着被删掉的数字。 */
static lv_obj_t *s_pair_cell_num[PAIR_CELLS];
/** 码格下方的状态文案（「配对码不对，请重新输入」等）。**不能省**：
 *  app_pair_text() 里那套文案是用户唯一能知道"为什么没配对成功"的地方，
 *  早先 apply_pair 只渲染标题、把这行丢了，于是失败时屏幕上什么都不变。 */
static lv_obj_t *s_pair_hint;
static lv_obj_t *s_pair_key[KP_KEY_COUNT]; /* 按 keypad_layout 出来的 12 个键位 */

/* 确认弹窗（解除绑定）。两个按钮的矩形来自 ui_geom.h —— 与 app_touch 的命中同源。
 * 这是本工程唯一一处「可点区域不是候选格」的界面，所以按钮对象必须能被用户看见，
 * 但**不能由 LVGL 接收点击**（手势归 touch_policy 判，见 build_confirm 里的注释）。 */
static lv_obj_t *s_confirm;
static lv_obj_t *s_confirm_title;
static lv_obj_t *s_confirm_body;
static lv_obj_t *s_confirm_btn[2]; /* [0]=取消 [1]=解除 */

/* A08 绑定二维码页。控件预建、运行期只改文本与显隐（与其余页面同一纪律）。 */
static lv_obj_t *s_bind_qr;
static lv_obj_t *s_qr;
static lv_obj_t *s_qr_title;
static lv_obj_t *s_qr_text;
static char      s_qr_payload[96]; /* 只在变化时 update，避免每帧重编码 */

/* V1.9 T35：Wi-Fi 覆盖页（扫描中 / 列表 / 空失败三态共用一层）。
 * 控件开机预建，运行期只显隐/改字；列表最多 12 行，与扫描上限一致。 */
static lv_obj_t *s_wifi;
static lv_obj_t *s_wifi_title;
static lv_obj_t *s_wifi_status;
/** A10 退出出口：右上角「返回」。几何与 touch 命中共用 ui_wifi_back_rect() */
static lv_obj_t *s_wifi_back;
/* V1.9 A8/A13：「再扫一次」按钮（仅扫描态可见，位置由 ui_wifi_retry_rect 决定） */
static lv_obj_t *s_wifi_retry;
static lv_obj_t *s_wifi_row[UI_WIFI_LIST_MAX];
static lv_obj_t *s_wifi_row_label[UI_WIFI_LIST_MAX];
static char      s_wifi_row_text[UI_WIFI_LIST_MAX][64];
static lv_obj_t *s_wifi_key[WIFI_KBD_COUNT];
static lv_obj_t *s_wifi_key_label[WIFI_KBD_COUNT];
static char      s_cur_wifi_title[64];
static char      s_cur_wifi_status[96];

static lv_obj_t *s_badge_net;
/**
 * Wi-Fi 状态角标（iPhone 风格：三条同心弧 + 底部圆点，透明底）。
 *
 * 图形开机画一次到 ARGB8888 canvas 缓冲（走 PSRAM），白/灰两版各一份；
 * 运行时只切显隐，不重绘、不 create/delete → 不碰 LVGL 堆抖动红线。
 * 联网白色限时 10 秒（app_state.h），离线灰色常显。
 *
 * 容器显示区域同时是触摸目标，几何由 ui_geom.h 提供（44×44）。
 */
static lv_obj_t *s_badge_net_icon_on;   /* 白：刚连上 */
static lv_obj_t *s_badge_net_icon_off;  /* 灰：断网 / 未连上 */
#define WIFI_ICON_PX       UI_WIFI_BADGE_SIZE          /* 44 */
#define WIFI_ICON_BUF_BYTES (WIFI_ICON_PX * WIFI_ICON_PX * 4) /* ARGB8888 = 7744B/版 */
/** 麦克风角标：**同时是触摸目标**，位置来自 ui_geom.h（与 app_touch 同一份几何）。
 *  文字用单字母 "M" 而不是"麦克风"：64px 见方的格子里放不下四个字，
 *  而"这句话到底什么意思"由旁边的横条（DISP_STR_MUTE）负责说清。 */
static lv_obj_t *s_badge_mute;
/** 降级角标（结果可能不准）。只在「真有一张照片在屏上」时出现 */
static lv_obj_t *s_badge_degraded;
/** 顶部常驻横条（静音 / 麦克风故障）。**屏上唯一能解释「为什么喊它没反应」的东西** */
static lv_obj_t *s_strip_hint;
static lv_obj_t *s_strip_hint_label;
/** A04 新照提示角标：ASCII "+"（字库无需重生成），只做补充，绝不覆盖正文 */
static lv_obj_t *s_badge_new;

/* 降级角标尺寸：它不是触摸目标，不需要与 touch 共享几何。 */
#define BADGE_DEG_W 140
#define BADGE_DEG_H  32

/* 缓存上一次的文案：lv_label_set_text 会触发重排，每帧无脑设置等于每帧全屏重排 */
static char s_cur_title[96];
static char s_cur_text[128];
/* 占位文案单独一份缓存：s_cur_text 是照片底部文字条的，两者不能互相覆盖 */
static char s_cur_ph[24];
/* 配对页状态行单独一份缓存：它和正文用的是两个不同 label。共用 s_cur_text 时，
 * 「配对页 → 照片页 → 再回配对页」会因缓存命中而跳过写入，屏上留着上一页的字。 */
static char s_cur_pair_hint[128];
/* 配对页标题同理：它与 s_center_title 是两个对象，共用缓存会在标题文字相同时
 * 只更新其中一个（另一页留着旧标题）。 */
static char s_cur_pair_title[96];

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

    /* 竖屏配对的两张图：只摆位置，不做任何缩放（disp_pair_layout 给原生尺寸） */
    for (int i = 0; i < 2; i++) {
        s_pair_img[i] = lv_image_create(s_photo);
        lv_obj_set_pos(s_pair_img[i], 0, 0);
        show(s_pair_img[i], false);
    }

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
        /* 1px **纯黑**描边 + 8px 圆角，是为了让相邻两张读成「两个格子」而不是一张拼图。
         *
         * 几何上相邻格的 x 差正好等于格宽（严丝合缝）—— 真在几何里留 2px 缝，
         * 手指落在那 2px 上就是「点了没反应」。所以缝只能画：每格自带 1px 描边，
         * 相邻两格自然叠出一道 2px 黑线，外轮廓也被压住。
         * 颜色用 COL_BG 而不是 COL_LINE：COL_LINE 的灰在明亮照片上等于没有。
         * clip_corner 必须开 —— 缩略图是子对象，不开它圆角只圆了底、图还是方的。 */
        lv_obj_set_style_border_color(s_strip_slot[i], lv_color_hex(COL_BG), 0);
        lv_obj_set_style_border_width(s_strip_slot[i], 1, 0);
        lv_obj_set_style_radius(s_strip_slot[i], 8, 0);
        lv_obj_set_style_clip_corner(s_strip_slot[i], true, 0);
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
    /* 页码：候选条上只有位置没有图时，页码是唯一能告诉用户「还有更多」的东西。
     *
     * 但它压在照片上，而照片什么颜色都有。原来用 20 号灰字直接画 —— 真机拍出来
     * 在天空/雪地那种亮背景上**完全看不见这行字**，等于没写。
     * 所以给它一个深色药丸底：由底色保证可读性，字色才敢固定用白。
     * 宽度必须改成 SIZE_CONTENT，否则 make_label 的 width=SCR_W-96 会让药丸横贯整屏。 */
    s_strip_label = make_label(s_photo, &ui_font_20, lv_color_hex(COL_TEXT));
    lv_obj_set_width(s_strip_label, LV_SIZE_CONTENT);
    lv_label_set_long_mode(s_strip_label, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_bg_color(s_strip_label, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_strip_label, LV_OPA_70, 0);
    lv_obj_set_style_radius(s_strip_label, 10, 0);
    lv_obj_set_style_pad_hor(s_strip_label, 12, 0);
    lv_obj_set_style_pad_ver(s_strip_label, 3, 0);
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
    lv_obj_align(s_pair_title, LV_ALIGN_TOP_MID, 0, 2);

    /* 6 个格子：**格子里画用户真正按下的数字**，而不是「涂实心表示已输入」。
     * 涂实心的版本里，输 1 和输 9 在屏上完全一样，用户输错一位无从核对 ——
     * 这正是配对失败最常见的原因。位置来自 keypad_code_cell：与命中同一套算术。 */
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
        lv_obj_set_style_pad_all(s_pair_cell[i], 0, 0);
        lv_obj_set_scrollable(s_pair_cell[i], false);
        lv_obj_set_clickable(s_pair_cell[i], false);

        /* 数字用独立 label（不能用 make_label：它强制 width=SCR_W-96 且 LONG_WRAP，
         * 66 宽的格子里会被排成竖排，一个字都看不见） */
        s_pair_cell_num[i] = lv_label_create(s_pair_cell[i]);
        lv_obj_set_style_text_font(s_pair_cell_num[i], &ui_font_48, 0);
        lv_obj_set_style_text_color(s_pair_cell_num[i], lv_color_hex(COL_BG), 0);
        lv_label_set_text(s_pair_cell_num[i], "");
        lv_obj_align(s_pair_cell_num[i], LV_ALIGN_CENTER, 0, 0);
    }

    /* 码格下方的状态行：占 108..136，20 号字（行高 22）刚好放下 */
    s_pair_hint = make_label(s_pair, &ui_font_20, lv_color_hex(COL_TEXT_SOFT));
    lv_obj_align(s_pair_hint, LV_ALIGN_TOP_MID, 0, 110);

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
        char txt[12];
        const bool is_del = (k->key == KP_KEY_DEL);
        if (is_del) {
            /* 「回退」而不是 "<-"，也不是「删除」：字库里没有「删」和「格」
             * （--symbols 里就没带），写上去是个空白豆腐块。
             * 「回退」两个字都在字库里，且对老人来说比一个细箭头明确得多 ——
             * 照片上那个 "<-" 细得像没画完。 */
            snprintf(txt, sizeof(txt), "回退");
        } else {
            snprintf(txt, sizeof(txt), "%u", (unsigned)k->key);
        }
        lv_obj_t *t = make_label(s_pair_key[i], &ui_font_28,
                                 lv_color_hex(is_del ? COL_TEXT_DIM : COL_TEXT));
        lv_label_set_text(t, txt);
        lv_obj_align(t, LV_ALIGN_CENTER, 0, 0);
        /* 只在前两个键上回读一次：这一行用来把「键上没字」两种成因分开 ——
         * 文本没设上（代码/内存）还是设上了但画不出来（字体/字形）。 */
        if (i < 2) {
            lv_area_t a;
            lv_obj_get_coords(t, &a);
            APP_LOGI("app_display", "pair_key_dbg",
                     "i=%d key=%u want=%s got=%s font=%p label_xywh=%d,%d,%d,%d",
                     i, (unsigned)k->key, txt, lv_label_get_text(t), (void *)&ui_font_28,
                     (int)a.x1, (int)a.y1, (int)lv_area_get_width(&a), (int)lv_area_get_height(&a));
        }
    }

    show(s_pair, false);
}

/**
 * 确认弹窗（解除绑定）。
 *
 * 布局三段：遮罩 → 面板 → 标题 / 说明 / 两个按钮。位置全部来自 ui_geom.h：
 * app_touch 用 ui_confirm_hit() 判命中，用的是同一组函数、同一对屏幕尺寸，
 * 所以「看着按了取消、实际解绑了」在结构上不可能发生。
 *
 * 按钮**不设 clickable**：与候选格、键盘键同一条规矩 —— LVGL 一旦接管点击，
 * 手势就不再经过 touch_policy，也就没人判「现在是不是在弹窗里」。
 */
/** A08 SET 短按的绑定二维码页：载荷只来自 app_state.qr_payload（SN 取不到就不显示）。 */
static void build_bind_qr(lv_obj_t *scr)
{
    s_bind_qr = lv_obj_create(scr);
    lv_obj_set_size(s_bind_qr, SCR_W, SCR_H);
    plain(s_bind_qr, lv_color_hex(COL_BG), LV_OPA_COVER);

    /* 文案复用 ui_model 既有字面量，字库（按源码中文字抽字）无需重生成 */
    s_qr_title = make_label(s_bind_qr, &ui_font_28, lv_color_hex(COL_TEXT));
    lv_obj_align(s_qr_title, LV_ALIGN_TOP_MID, 0, 24);
    lv_label_set_text(s_qr_title, "用手机连上相框");

    /* QR 控件本体：屏上物理可见才有效，不含 Wi-Fi 密码/令牌/household_id/URL。
     * 必须白底黑码：LVGL 的 dark_color 是「码点」、light_color 是「底」。
     * 曾把 dark 误设为 COL_TEXT(0xFFFFFF)，与 light 同为白 → 码点隐形，
     * 真机只剩一块白方块（2026-12-04 实拍确认）。扫码要的是最大对比度，
     * 这里不沿用深色 UI 的浅色文字色。 */
    s_qr = lv_qrcode_create(s_bind_qr);
    lv_qrcode_set_size(s_qr, 280);
    lv_qrcode_set_dark_color(s_qr, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(s_qr, lv_color_hex(0xFFFFFF));
    lv_obj_align(s_qr, LV_ALIGN_CENTER, 0, 8);

    s_qr_text = make_label(s_bind_qr, &ui_font_20, lv_color_hex(COL_TEXT_DIM));
    lv_obj_align(s_qr_text, LV_ALIGN_BOTTOM_MID, 0, -60);
    lv_label_set_text(s_qr_text, "在手机小程序里选相框");

    s_qr_payload[0] = '\0';
    show(s_bind_qr, false);
}

static void build_confirm(lv_obj_t *scr)
{
    s_confirm = lv_obj_create(scr);
    lv_obj_set_size(s_confirm, SCR_W, SCR_H);
    /* 遮罩：照片还在下面，压暗而不是盖黑 —— 用户要能认出"我解绑的是哪台相框" */
    plain(s_confirm, lv_color_hex(COL_BG), LV_OPA_80);
    lv_obj_set_clickable(s_confirm, false);

    const cand_rect_t p = ui_confirm_panel_rect(SCR_W, SCR_H);
    lv_obj_t *panel = lv_obj_create(s_confirm);
    lv_obj_set_pos(panel, p.x, p.y);
    lv_obj_set_size(panel, p.w, p.h);
    lv_obj_set_style_bg_color(panel, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 16, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_set_scrollable(panel, false);
    lv_obj_set_clickable(panel, false);

    /* 标题与说明用独立 label 而不是 make_label：后者强制 width=SCR_W-96，
     * 比面板(520)还宽，中文会排出面板外（角标那次踩过同样的坑）。 */
    s_confirm_title = lv_label_create(panel);
    lv_obj_set_style_text_font(s_confirm_title, &ui_font_28, 0);
    lv_obj_set_style_text_color(s_confirm_title, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_align(s_confirm_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_confirm_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_confirm_title, (int32_t)p.w - 48);
    lv_obj_align(s_confirm_title, LV_ALIGN_TOP_MID, 0, 26);
    lv_label_set_text(s_confirm_title, "解除绑定？");

    s_confirm_body = lv_label_create(panel);
    lv_obj_set_style_text_font(s_confirm_body, &ui_font_20, 0);
    lv_obj_set_style_text_color(s_confirm_body, lv_color_hex(COL_TEXT_DIM), 0);
    lv_obj_set_style_text_align(s_confirm_body, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_confirm_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_confirm_body, (int32_t)p.w - 64);
    lv_obj_align(s_confirm_body, LV_ALIGN_TOP_MID, 0, 80);
    lv_label_set_text(s_confirm_body, "");

    static const char *btn_text[2] = { "取消", "解除" };
    for (int i = 0; i < 2; i++) {
        const ui_confirm_hit_t which = (i == 0) ? UI_CONFIRM_HIT_CANCEL : UI_CONFIRM_HIT_OK;
        const cand_rect_t b = ui_confirm_btn_rect(SCR_W, SCR_H, which);
        s_confirm_btn[i] = lv_obj_create(panel);
        lv_obj_set_pos(s_confirm_btn[i], b.x - p.x, b.y - p.y); /* 面板内相对坐标 */
        lv_obj_set_size(s_confirm_btn[i], b.w, b.h);
        lv_obj_set_style_bg_color(s_confirm_btn[i],
                                  lv_color_hex((i == 0) ? COL_BTN : COL_WARN), 0);
        lv_obj_set_style_bg_opa(s_confirm_btn[i], LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_confirm_btn[i], 12, 0);
        lv_obj_set_style_border_width(s_confirm_btn[i], 0, 0);
        lv_obj_set_style_pad_all(s_confirm_btn[i], 0, 0);
        lv_obj_set_scrollable(s_confirm_btn[i], false);
        lv_obj_set_clickable(s_confirm_btn[i], false);

        lv_obj_t *t = lv_label_create(s_confirm_btn[i]);
        lv_obj_set_style_text_font(t, &ui_font_28, 0);
        lv_obj_set_style_text_color(t, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(t, btn_text[i]);
        lv_obj_align(t, LV_ALIGN_CENTER, 0, 0);
    }

    show(s_confirm, false);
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
 *   │ 麦克风已关闭 · 点 M 开启       (ui_hint_bar)     │ Wi │ 12..56
 *   ├───────────────────────────────────────────────┴────┤
 *   │                                                  │ 麦 │ 68..132
 *   │                                 [结果可能不准] 196..228│
 *   │                     照片 / 大字                      │
 *
 * Wi-Fi 状态位于右上角，麦克风按钮紧随其下；横条不与触摸区域重叠。
 */
static void place_badges(void)
{
    const cand_rect_t mb = ui_mic_badge_rect(SCR_W, SCR_H);

    lv_obj_set_pos(s_badge_mute, mb.x, mb.y);
    lv_obj_set_size(s_badge_mute, mb.w, mb.h);

    /* 与 app_touch 判命中同一个函数：不许在这里重写 44 或偏移算式。 */
    const cand_rect_t wb = ui_wifi_badge_rect(SCR_W, SCR_H);
    lv_obj_set_pos(s_badge_net, wb.x, wb.y);
    lv_obj_set_size(s_badge_net, wb.w, wb.h);

    lv_obj_set_pos(s_badge_degraded,
                   SCR_W - UI_EDGE_MARGIN - BADGE_DEG_W,
                   (int32_t)mb.y + mb.h + 8);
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

/**
 * 画 iPhone 风格 Wi-Fi 图标到 ARGB8888 缓冲：三条同心弧 + 底部实心圆点，透明底。
 * 纯整数运算（无 math.h），开机只画一次；buffer 布局为小端 [B,G,R,A]。
 *
 * 几何：44×44 画布，弧圆心 (22,30)、半径 9/15/21、弧宽约 2px、上半开口朝下；
 *      底部圆点中心 (22,35)、半径约 2.5px。与触摸几何无关（触摸走 ui_geom）。
 */
static void draw_wifi_icon(uint8_t *buf, uint8_t r, uint8_t g, uint8_t b)
{
    memset(buf, 0, WIFI_ICON_BUF_BYTES); /* alpha=0 → 全透明背景 */

    const int cx = WIFI_ICON_PX / 2;
    const int cy = 30;
    static const int radii[3] = { 9, 15, 21 };

    for (int y = 0; y < WIFI_ICON_PX; y++) {
        for (int x = 0; x < WIFI_ICON_PX; x++) {
            const int dx = x - cx;
            const int dy = cy - y; /* 向上为正 */
            bool lit = false;

            /* iPhone Wi-Fi 弧：以底部圆点为圆心的三段同心弧，张角限制在
             * ±60° 内（dx/dx²+dy² 的横向投影 < √3/2），否则半圆会横贯到
             * 屏幕两侧、不像 iOS 图标。dy>=0 只取上半。 */
            if (dy >= 0) {
                const int d2 = dx * dx + dy * dy;
                /* 张角判定用整数：|dx| < √3·dy ≈ 1.732·dy → 3·dx² < 9·dy²（留余量） */
                if (3 * dx * dx < 9 * dy * dy) {
                    for (int i = 0; i < 3; i++) {
                        const int rr = radii[i];
                        if (d2 >= (rr - 1) * (rr - 1) && d2 <= (rr + 1) * (rr + 1)) {
                            lit = true;
                            break;
                        }
                    }
                }
            }
            /* 底部圆点 */
            const int pdx = dx;
            const int pdy = y - 35;
            if (pdx * pdx + pdy * pdy <= 6) {
                lit = true;
            }

            if (lit) {
                uint8_t *px = buf + (y * WIFI_ICON_PX + x) * 4;
                px[0] = b;
                px[1] = g;
                px[2] = r;
                px[3] = 0xFF;
            }
        }
    }
}

static void build_badges(lv_obj_t *scr)
{
    s_badge_net = lv_obj_create(scr);
    lv_obj_set_size(s_badge_net, UI_WIFI_BADGE_SIZE, UI_WIFI_BADGE_SIZE);
    lv_obj_set_style_bg_opa(s_badge_net, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_badge_net, 0, 0);
    lv_obj_set_style_pad_all(s_badge_net, 0, 0);
    lv_obj_set_scrollable(s_badge_net, false);
    lv_obj_set_clickable(s_badge_net, false);
    /* iPhone 风格 Wi-Fi 图标：开机画白/灰两版到 canvas 缓冲，运行时只切显隐
     * （不重绘、不 create/delete）。两版叠在同一容器居中。
     *
     * 缓冲必须走 lv_malloc（custom allocator → PSRAM），不能用 static 数组：
     * static 会落内部 RAM .bss，两版 15.5KB 直接吃掉语音腾出的连续堆。
     * 分配失败就不建图标（角标容器仍在、触摸仍可用），绝不拿 NULL 给 canvas。 */
    uint8_t *buf_on  = (uint8_t *)lv_malloc(WIFI_ICON_BUF_BYTES);
    uint8_t *buf_off = (uint8_t *)lv_malloc(WIFI_ICON_BUF_BYTES);
    if (buf_on != NULL && buf_off != NULL) {
        draw_wifi_icon(buf_on, 0xFF, 0xFF, 0xFF);          /* 白 */
        draw_wifi_icon(buf_off, 0x8E, 0x8E, 0x93);         /* 灰 COL_TEXT_DIM */

        s_badge_net_icon_on = lv_canvas_create(s_badge_net);
        lv_canvas_set_buffer(s_badge_net_icon_on, buf_on,
                             WIFI_ICON_PX, WIFI_ICON_PX, LV_COLOR_FORMAT_ARGB8888);
        lv_obj_set_size(s_badge_net_icon_on, WIFI_ICON_PX, WIFI_ICON_PX);
        lv_obj_align(s_badge_net_icon_on, LV_ALIGN_CENTER, 0, 0);

        s_badge_net_icon_off = lv_canvas_create(s_badge_net);
        lv_canvas_set_buffer(s_badge_net_icon_off, buf_off,
                             WIFI_ICON_PX, WIFI_ICON_PX, LV_COLOR_FORMAT_ARGB8888);
        lv_obj_set_size(s_badge_net_icon_off, WIFI_ICON_PX, WIFI_ICON_PX);
        lv_obj_align(s_badge_net_icon_off, LV_ALIGN_CENTER, 0, 0);
    } else {
        APP_LOGW("app_display", "wifi_icon", "canvas buf OOM; badge icon hidden");
        if (buf_on != NULL)  { lv_free(buf_on); }
        if (buf_off != NULL) { lv_free(buf_off); }
    }

    /* 首帧之前先隐藏；真正的显隐与白/灰由 apply 按 disp_frame 的 badge 位决定 */
    show(s_badge_net_icon_on, false);
    show(s_badge_net_icon_off, false);
    show(s_badge_net, false);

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

    /* ---- A04 新照角标（+ 药丸，非阻断，不占正文）---- */
    const cand_rect_t mb_new = ui_mic_badge_rect(SCR_W, SCR_H);
    s_badge_new = lv_obj_create(scr);
    lv_obj_set_size(s_badge_new, 32, 32);
    lv_obj_set_pos(s_badge_new, SCR_W - UI_EDGE_MARGIN - 32,
                   (int32_t)mb_new.y + mb_new.h + 8 + BADGE_DEG_H + 8);
    lv_obj_set_style_bg_color(s_badge_new, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(s_badge_new, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_badge_new, 0, 0);
    lv_obj_set_style_radius(s_badge_new, 16, 0);
    lv_obj_set_style_pad_all(s_badge_new, 0, 0);
    lv_obj_set_scrollable(s_badge_new, false);
    lv_obj_set_clickable(s_badge_new, false);
    lv_obj_t *ln = lv_label_create(s_badge_new);
    lv_obj_set_style_text_font(ln, &ui_font_28, 0);
    lv_obj_set_style_text_color(ln, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(ln, "+");
    lv_obj_align(ln, LV_ALIGN_CENTER, 0, 0);
    show(s_badge_new, false);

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

/**
 * V1.9 T35：Wi-Fi 覆盖页控件树（预建，不 create/delete）。
 *
 * 三态共用一层：
 *   - 扫描中：title=「正在查找」、status=「请稍后重试」、无行；
 *   - 列表：12 行预建，运行时只显隐/改字（SSID + dBm，ASCII 字库已有）；
 *   - 空/失败：title + status 两句，无行。
 * 文案本身由 ui_model 决定，本函数只做布局，不自己写状态文案。
 */
static void build_wifi(lv_obj_t *scr)
{
    s_wifi = lv_obj_create(scr);
    lv_obj_set_size(s_wifi, SCR_W, SCR_H);
    plain(s_wifi, lv_color_hex(COL_BG), LV_OPA_COVER);
    lv_obj_set_style_border_width(s_wifi, 0, 0);
    lv_obj_set_style_pad_all(s_wifi, 0, 0);
    lv_obj_set_scrollable(s_wifi, false);
    lv_obj_set_clickable(s_wifi, false);

    s_wifi_title = make_label(s_wifi, &ui_font_28, lv_color_hex(COL_TEXT));
    lv_obj_set_width(s_wifi_title, SCR_W - 2 * UI_EDGE_MARGIN);
    lv_obj_align(s_wifi_title, LV_ALIGN_TOP_MID, 0, 24);

    s_wifi_status = make_label(s_wifi, &ui_font_20, lv_color_hex(COL_TEXT_DIM));
    lv_obj_set_width(s_wifi_status, SCR_W - 2 * UI_EDGE_MARGIN);
    lv_obj_align(s_wifi_status, LV_ALIGN_TOP_MID, 0, 78);

    /* A10「返回」：覆盖页期间 Wi-Fi 角标隐藏，右上角这块空区复用成出口。
     * 位置/尺寸只从 ui_wifi_back_rect() 取，touch 用同一个函数判命中；
     * 显式不可点击，手势仍全部归 touch_policy（LVGL 不接收点击）。 */
    const cand_rect_t back = ui_wifi_back_rect(SCR_W, SCR_H);
    s_wifi_back = lv_obj_create(s_wifi);
    lv_obj_set_pos(s_wifi_back, back.x, back.y);
    lv_obj_set_size(s_wifi_back, back.w, back.h);
    lv_obj_set_style_bg_color(s_wifi_back, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(s_wifi_back, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_wifi_back, 0, 0);
    lv_obj_set_style_radius(s_wifi_back, 8, 0);
    lv_obj_set_style_pad_all(s_wifi_back, 0, 0);
    lv_obj_set_scrollable(s_wifi_back, false);
    lv_obj_set_clickable(s_wifi_back, false);
    lv_obj_t *back_label = lv_label_create(s_wifi_back);
    lv_obj_set_style_text_font(back_label, &ui_font_20, 0);
    lv_obj_set_style_text_color(back_label, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(back_label, "返回");
    lv_obj_center(back_label);
    show(s_wifi_back, false);

    /* A8/A13「再扫一次」：文案承诺了「再扫一次或点返回」，就必须真有一个能点的入口。
     * 几何只从 ui_wifi_retry_rect() 取，touch 用 ui_wifi_retry_hit() 判命中；
     * 仅在扫描态（frame.wifi_scan）显示，列表 / 密码页同一坐标是列表行 / 键盘。 */
    const cand_rect_t retry = ui_wifi_retry_rect(SCR_W, SCR_H);
    s_wifi_retry = lv_obj_create(s_wifi);
    lv_obj_set_pos(s_wifi_retry, retry.x, retry.y);
    lv_obj_set_size(s_wifi_retry, retry.w, retry.h);
    lv_obj_set_style_bg_color(s_wifi_retry, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(s_wifi_retry, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_wifi_retry, 0, 0);
    lv_obj_set_style_radius(s_wifi_retry, 8, 0);
    lv_obj_set_style_pad_all(s_wifi_retry, 0, 0);
    lv_obj_set_scrollable(s_wifi_retry, false);
    lv_obj_set_clickable(s_wifi_retry, false);
    lv_obj_t *retry_label = lv_label_create(s_wifi_retry);
    lv_obj_set_style_text_font(retry_label, &ui_font_28, 0);
    lv_obj_set_style_text_color(retry_label, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(retry_label, "再扫一次");
    lv_obj_center(retry_label);
    show(s_wifi_retry, false);

    /* 12 行 × 28px：y=124..460，底部留 20px；行高 28 > 20 号字，
     * 保证老人看得清、点得到（T36 加命中时按同一行高算）。 */
    for (int i = 0; i < (int)UI_WIFI_LIST_MAX; i++) {
        s_wifi_row[i] = lv_obj_create(s_wifi);
        lv_obj_set_size(s_wifi_row[i], SCR_W - 2 * UI_EDGE_MARGIN, 28);
        lv_obj_set_pos(s_wifi_row[i], UI_EDGE_MARGIN, (int16_t)(124 + i * 28));
        lv_obj_set_style_bg_color(s_wifi_row[i], lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(s_wifi_row[i], LV_OPA_80, 0);
        lv_obj_set_style_border_width(s_wifi_row[i], 0, 0);
        lv_obj_set_style_radius(s_wifi_row[i], 6, 0);
        lv_obj_set_style_pad_all(s_wifi_row[i], 0, 0);
        lv_obj_set_scrollable(s_wifi_row[i], false);
        lv_obj_set_clickable(s_wifi_row[i], false); /* 命中判定走 touch_policy（T36） */

        s_wifi_row_label[i] = make_label(s_wifi_row[i], &ui_font_20, lv_color_hex(COL_TEXT));
        lv_obj_set_width(s_wifi_row_label[i], SCR_W - 2 * UI_EDGE_MARGIN - 24);
        lv_obj_align(s_wifi_row_label[i], LV_ALIGN_LEFT_MID, 12, 0);
        lv_label_set_text(s_wifi_row_label[i], "");
        s_wifi_row_text[i][0] = '\0';
        show(s_wifi_row[i], false);
    }

    const wifi_kbd_t kbd = wifi_kbd_layout(SCR_W, SCR_H);
    for (uint8_t i = 0; i < WIFI_KBD_COUNT; i++) {
        s_wifi_key[i] = lv_obj_create(s_wifi);
        lv_obj_set_pos(s_wifi_key[i], kbd.key[i].x, kbd.key[i].y);
        lv_obj_set_size(s_wifi_key[i], kbd.key[i].w, kbd.key[i].h);
        lv_obj_set_style_bg_color(s_wifi_key[i], lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(s_wifi_key[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_wifi_key[i], 0, 0);
        lv_obj_set_style_radius(s_wifi_key[i], 5, 0);
        lv_obj_set_clickable(s_wifi_key[i], false);
        s_wifi_key_label[i] = make_label(s_wifi_key[i], &ui_font_20, lv_color_hex(COL_TEXT));
        lv_obj_center(s_wifi_key_label[i]);
        const uint8_t key = kbd.key[i].key;
        if (key == WIFI_KEY_BKSP) {
            lv_label_set_text(s_wifi_key_label[i], "退格");
        } else if (key == WIFI_KEY_ENTER) {
            lv_label_set_text(s_wifi_key_label[i], "确定");
        } else if (key == WIFI_KEY_ESC) {
            lv_label_set_text(s_wifi_key_label[i], "返回");
        } else if (key == WIFI_KEY_SHIFT) {
            lv_label_set_text(s_wifi_key_label[i], "A/a");
        } else {
            char text[2] = {(char)key, '\0'};
            lv_label_set_text(s_wifi_key_label[i], text);
        }
        show(s_wifi_key[i], false);
    }

    s_cur_wifi_title[0] = '\0';
    s_cur_wifi_status[0] = '\0';
    show(s_wifi, false);
}

void display_ui_create(void)
{
    lv_obj_t *scr = lv_screen_active();
    plain(scr, lv_color_hex(COL_BG), LV_OPA_COVER);

    build_center(scr);
    build_photo(scr);
    build_ota(scr);
    build_pair(scr);
    build_confirm(scr);
    build_bind_qr(scr);
    build_wifi(scr);
    build_badges(scr);

    s_cur_title[0] = '\0';
    s_cur_text[0] = '\0';
    s_cur_pair_hint[0] = '\0';
    s_cur_pair_title[0] = '\0';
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

    /* A09：只有两张像素都在、且 disp_pair_layout 判定「原生尺寸并排放得下」才拼版。
     * 拼版只用 lv_obj_set_pos 摆已解码的 L1，lv_image 不做缩放 —— 零二次缩放、不改 L1 尺寸。
     * 无配对/只有一张/解码失败 → pair_on=false，下面照旧单张完整适配。 */
    bool pair_on = false;
    disp_pair_layout_t pl;
    memset(&pl, 0, sizeof(pl));
    if (ready && set != NULL && set->pair != NULL &&
        set->pair[0].pixels != NULL && set->pair[1].pixels != NULL) {
        pl = disp_pair_layout(SCR_W, SCR_H,
                              set->pair[0].w, set->pair[0].h,
                              set->pair[1].w, set->pair[1].h);
        pair_on = pl.pair;
    }
    for (int i = 0; i < 2; i++) {
        if (pair_on) {
            bind_image(s_pair_img[i], &s_pair_dsc[i], &s_pair_bound[i], &set->pair[i]);
            lv_obj_set_pos(s_pair_img[i], (i == 0) ? pl.x0 : pl.x1,
                           (int16_t)((SCR_H - pl.h) / 2));
        }
        show(s_pair_img[i], pair_on);
    }

    if (has_px && !pair_on) {
        bind_image(s_photo_img, &s_dsc, &s_dsc_data, main_px);
    }
    show(s_photo_img, has_px && !pair_on);
    if (!has_px && !pair_on) {
        set_text_if_changed(s_photo_loading, ready ? "照片无法显示" : "照片正在加载",
                            s_cur_ph, sizeof(s_cur_ph));
    }
    show(s_photo_loading, !has_px && !pair_on);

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

/**
 * 确认弹窗的内容。标题/说明都来自 ui_model 的事件文案，这里只兜底一个字面量，
 * 绝不自己改口径（文案的唯一来源是 app_ui_model，两处各写一句必然不一致）。
 */
static void apply_confirm(const disp_frame_t *f, const char *title, const char *text)
{
    (void)f;
    const char *t = (title != NULL && title[0] != '\0') ? title : "解除绑定？";
    set_text_if_changed(s_confirm_title, t, s_cur_title, sizeof(s_cur_title));
    set_text_if_changed(s_confirm_body, (text != NULL) ? text : "", s_cur_text,
                        sizeof(s_cur_text));
    show(s_confirm, true);
}

static void apply_pair(const disp_frame_t *f, const char *title, const char *text)
{
    const char *t = (title != NULL && title[0] != '\0') ? title : "输入配对码";
    set_text_if_changed(s_pair_title, t, s_cur_pair_title, sizeof(s_cur_pair_title));

    /* 状态文案：唯一告诉用户「为什么没成功」的地方（配对码不对 / 已被用过 /
     * 网络不通 / 冷却中）。早先这里被整段丢掉，失败时屏上毫无变化 —— 用户只能
     * 反复重按，最后认为设备坏了。 */
    set_text_if_changed(s_pair_hint, (text != NULL) ? text : "请输入 6 位配对码",
                        s_cur_pair_hint, sizeof(s_cur_pair_hint));

    for (int i = 0; i < PAIR_CELLS; i++) {
        const char c = f->entry[i];
        const bool filled = (c >= '0' && c <= '9');
        /* 下一位待输入格：边框提亮，让「现在该按第几位」一眼可见。
         * 不计入 frame（它由 entry_len 决定，已在帧里），这里只是随位重算。 */
        const bool next = (!filled && (i == (int)f->entry_len));

        lv_obj_set_style_bg_color(s_pair_cell[i],
                                  lv_color_hex(filled ? COL_TEXT : COL_BG), 0);
        lv_obj_set_style_border_color(s_pair_cell[i],
                                      lv_color_hex(filled ? COL_TEXT
                                                          : (next ? COL_TEXT : COL_LINE_STRONG)), 0);
        lv_obj_set_style_border_width(s_pair_cell[i], filled ? 0 : (next ? 3 : 2), 0);

        /* 数字：填了才画出对应字符，没填就是空串。
         * 深色字压在白色格子上 —— 照片相框的距离下，白底黑字比黑底白字更清楚。 */
        char s[2] = { filled ? c : '\0', '\0' };
        if (strcmp(lv_label_get_text(s_pair_cell_num[i]), s) != 0) {
            lv_label_set_text(s_pair_cell_num[i], s);
        }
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

static void apply_bind_qr(void)
{
    app_state_t st;
    char payload[sizeof(s_qr_payload)];
    payload[0] = '\0';
    if (app_state_get(&st) == APP_OK) {
        snprintf(payload, sizeof(payload), "%s", st.qr_payload);
    }
    /* 空载荷不画码：SN 取不到时 ui_model 也不会进本场景，这里是第二道保险 */
    if (payload[0] == '\0') {
        show(s_bind_qr, false);
        return;
    }
    if (strcmp(payload, s_qr_payload) != 0) {
        snprintf(s_qr_payload, sizeof(s_qr_payload), "%s", payload);
        lv_qrcode_set_data(s_qr, s_qr_payload);
    }
    show(s_bind_qr, true);
}

/**
 * V1.9 T35：Wi-Fi 覆盖页三态。
 *
 * 判断只看「有几条列表」：n>0 = 列表；n==0 = 扫描中或空/失败（title/text 由
 * ui_model 决定）。这样不新增状态字段，也不会出现「列表页显示搜索中」。
 */
static void apply_wifi(const disp_frame_t *f, const char *title, const char *text,
                       const ui_wifi_list_t *wifi)
{
    const bool password =
        (title != NULL && strstr(title, "密码") != NULL);
    const uint8_t n = (wifi != NULL)
                          ? ((wifi->count > UI_WIFI_LIST_MAX) ? UI_WIFI_LIST_MAX : wifi->count)
                          : 0U;

    const char *head = (title != NULL && title[0] != '\0') ? title : "Wi-Fi";
    set_text_if_changed(s_wifi_title, head, s_cur_wifi_title, sizeof(s_cur_wifi_title));

    const char *status = (n > 0U) ? "" : ((text != NULL) ? text : "");
    set_text_if_changed(s_wifi_status, status, s_cur_wifi_status, sizeof(s_cur_wifi_status));
    show(s_wifi_status, status[0] != '\0');

    for (int i = 0; i < (int)UI_WIFI_LIST_MAX; i++) {
        if (password) {
            show(s_wifi_row[i], false);
            continue;
        }
        if (i >= (int)n) {
            show(s_wifi_row[i], false);
            continue;
        }
        char line[64];
        snprintf(line, sizeof(line), "%.32s   %d dBm",
                 wifi->ap[i].ssid, (int)wifi->ap[i].rssi);
        if (strncmp(s_wifi_row_text[i], line, sizeof(s_wifi_row_text[i]) - 1) != 0) {
            snprintf(s_wifi_row_text[i], sizeof(s_wifi_row_text[i]), "%s", line);
            lv_label_set_text(s_wifi_row_label[i], s_wifi_row_text[i]);
        }
        show(s_wifi_row[i], true);
    }
    for (uint8_t i = 0; i < WIFI_KBD_COUNT; i++) {
        show(s_wifi_key[i], password);
    }
    show(s_wifi, true);
    /* 能进到这里就说明 f->main == DISP_MAIN_WIFI（disp_policy 对四个 WIFI_*
     * 场景的唯一映射）：SCAN / LIST / PASS / CONNECT 都画返回键，无需本层枚举场景。 */
    show(s_wifi_back, true);
    /* 「再扫一次」只在扫描态（frame.wifi_scan）出现：列表 / 密码页不画，避免被
     * 误认成行或键；是否显示由 disp_policy 从 scene 折算，本层不读快照。 */
    show(s_wifi_retry, f->wifi_scan);
}

void display_ui_apply(const disp_frame_t *f, const char *title, const char *text,
                      const photo_set_t *px, const ui_wifi_list_t *wifi)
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
    show(s_confirm, false);
    show(s_bind_qr, false);
    show(s_wifi, false);
    show(s_wifi_back, false); /* 非覆盖页不残留「返回」（尤其照片页同位置是 Wi-Fi 角标） */
    show(s_wifi_retry, false); /* 非覆盖页不残留「再扫一次」（屏幕中心不能被按钮占着） */

    switch (f->main) {
    case DISP_MAIN_PHOTO:    apply_photo(f, text, px);      break;
    case DISP_MAIN_OTA:      apply_ota(f, text);            break;
    case DISP_MAIN_PAIR:     apply_pair(f, title, text);    break;
    case DISP_MAIN_CONFIRM:  apply_confirm(f, title, text); break;
    case DISP_MAIN_BIND_QR:  apply_bind_qr();               break;
    case DISP_MAIN_WIFI:     apply_wifi(f, title, text, wifi); break;
    default:                 apply_center(f, title, text);  break;
    }

    /* Wi-Fi 状态图标：白=刚连上（10 秒内），灰=断网（S3）或未连上（S4）。
     * 两个 badge 位互斥由 disp_policy 保证：net_up 为真只给 NET_ON，
     * 为假只给 NET。渲染层只切两版 canvas 的显隐（不重绘），点击由 touch_policy 路由。 */
    const bool net_on  = (f->badges & DISP_BADGE_NET_ON) != 0;
    const bool net_off = (f->badges & DISP_BADGE_NET) != 0;
    show(s_badge_net_icon_on, net_on);
    show(s_badge_net_icon_off, net_off);
    show(s_badge_net, net_on || net_off);

    show(s_badge_mute, (f->badges & DISP_BADGE_MUTE) != 0);
    show(s_badge_degraded, (f->badges & DISP_BADGE_DEGRADED) != 0);
    /* A04 新照角标：只叠加一个 "+" 药丸，main / title / text 一个都不动 */
    show(s_badge_new, (f->badges & DISP_BADGE_NEW_PHOTO) != 0);

    /* 顶部常驻横条。文案由 disp_policy.h 的 DISP_STR_* 唯一决定（PRD §6 #10/#11），
     * 这里只做「三态 → 一句话」的映射，不自己写任何一个字。 */
    const char *hint = NULL;
    switch (f->strip_hint) {
    case DISP_STRIP_MUTE:      hint = DISP_STR_MUTE;      break;
    case DISP_STRIP_MIC_FAULT: hint = DISP_STR_MIC_FAULT; break;
    case DISP_STRIP_UNBIND:    hint = DISP_STR_UNBIND;    break;
    /* V1.9 T34b（A4）：复用同一条 s_strip_hint 横条，不新增控件、不改几何。 */
    case DISP_STRIP_WIFI_NOT_CONNECTED: hint = DISP_STR_WIFI_NOT_CONNECTED; break;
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
