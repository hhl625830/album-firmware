/**
 * disp_policy.h — 快照到渲染计划的纯逻辑仲裁（开发文档 §1.2 app_display）
 *
 * 为什么需要这一层：`app_ui_model` 只回答「现在是什么语义」（scene + 标题/正文），
 * 它不回答「屏幕上到底画几块」。这两件事混在一起时会长出真 bug：
 *
 *   1. `EV_CACHE_LOW_SPACE` 只改 text 不改 scene —— 于是照片占满屏，中间压一行
 *      「存储空间不足」，看起来像照片坏了。需要仲裁出「照片主体 + 提示条」。
 *   2. `SCENE_PHOTO` 已切过去、但照片还没解码完（命令执行机 ack 了、commit 还没到），
 *      此时 cur_asset_id 为空。没有这一层就画一个纯黑的全屏 —— 用户以为死机。
 *   3. 唤醒/检索时屏上还有上一张照片。如果沿用「有 asset 就画」，用户会以为新图就是
 *      旧图。必须显式判定 photo=NONE。
 *   4. 灯与背光的时机：首帧就绪前点背光会看到花屏；灯关掉时不能丢任何状态语义。
 *
 * 本模块**只做判断，不做渲染、不碰 LVGL、不读时钟、不写全局状态**：
 * 同样的输入必须得到同样的输出，才能在没有屏幕的机器上被断言。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_state.h"
#include "app_ui_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 主区域画什么。布局由渲染层按此选择，逻辑不关心像素 */
typedef enum {
    DISP_MAIN_BOOT = 0, /* 启动自检动效 */
    DISP_MAIN_IDLE,     /* 待机大字 */
    DISP_MAIN_PHOTO,    /* 照片铺满 800x480（占位图与真图同布局） */
    DISP_MAIN_NOTICE,   /* 大字提示：听 / 查 / 没找到 / 配网 / 故障 */
    DISP_MAIN_OTA,      /* 进度环 + 百分比 */
    DISP_MAIN_PAIR,     /* 6 格配对码 + 屏幕键盘 */
    DISP_MAIN_CONFIRM,  /* 确认弹窗（解除绑定）：面板 + 取消/解除两个按钮 */
    /* V1.3 T04 追加：SET 短按的绑定二维码页（大字 + lv_qrcode）。
     * 只有 app_state.qr_payload 非空才进本场景，SN 取不到绝不编造。 */
    DISP_MAIN_BIND_QR,
    /* V1.9 T35：Wi-Fi 配网覆盖页（扫描中 / 列表 / 空或失败三态共用一层，
     * 具体态由 title/text 与 ui_model 的列表条数决定）。 */
    DISP_MAIN_WIFI
} disp_main_t;

/**
 * 照片区域的三态。
 *
 * `LOADING` 与 `NONE` 必须分开：前者要画占位（并保持 PHOTO 布局不动），
 * 后者是「屏上本来就不该有照片」。合成一个状态就只能靠 scene 二次判断，
 * 判断漏一处就是黑屏。
 */
typedef enum {
    DISP_PHOTO_NONE = 0, /* 不该有照片 */
    DISP_PHOTO_LOADING,  /* 该有、还没就绪 —— 画占位，不许黑屏 */
    DISP_PHOTO_READY     /* asset 已确定，可画像素 */
} disp_photo_t;

/**
 * 角标位。角标的意义是「不占正文也能说清的状态」——
 * 配对界面正文被配对指令占满时，断网仍要可见，否则用户不知道为什么按了没反应。
 *
 * 只收「写者唯一且语义确定」的两项：net_up 由 app_net 独占写、muted 由 voice 独占写。
 * SD 故障不在此列 —— `sd_ok=false` 分不清「卡坏」与「BSP 设备表未生成」（当前就是后者），
 * 做成角标会常亮误报；SD 真实故障走 `EV_SD_FAULT` → SCENE_FAULT + 正文，那才是用户能处理的。
 */
enum {
    /* 灰色 Wi-Fi 角标：断网（S3，判据 net_ever_up && !net_up 原样保留）
     * 或初始化完成但从未连上（S4）。两者图标相同，差异只在用户可读的语义。 */
    DISP_BADGE_NET  = 1u << 0,
    DISP_BADGE_MUTE = 1u << 1,
    /* 检索降级但仍返回了候选（engine != hybrid）。PRD §5 L4 的裁定：
     * 降级**降为角标**，不许切空场景 —— 旧实现把 EV_SEARCH_DEGRADED 切到
     * SCENE_EMPTY，等于用一张空页面覆盖掉刚刚拿到的结果，用户看到「结果可能不准」
     * 却看不到任何结果。角标的语义正是「不占正文也能说清的状态」，与 NET / MUTE 同一类。
     * 写者唯一：ui_model（来自 EV_SEARCH_DEGRADED / 检索结果 flags 位）。 */
    DISP_BADGE_DEGRADED = 1u << 2,
    /**
     * A04 新照到达提示：非阻断角标（屏上用 ASCII "+" 药丸，避免改字库）。
     * 它与换图解耦 —— 点一条 EV_NEW_PHOTO_HINT 只可能多亮这个角标，
     * 绝不会改 main / 覆盖 title / text / 抢候选条。
     * 写者唯一：disp_policy（来自 disp_env_t.new_photo_hint）。
     */
    DISP_BADGE_NEW_PHOTO = 1u << 3,
    /* V1.9：白色 Wi-Fi 标记（S2，net_up==true；app_display 限制显示 10 秒）。
     * 与 DISP_BADGE_NET 分开而不是复用「有角标 + 再读 net_up」：
     * 渲染层只拿到帧，不能回读 app_state；两个位让「画哪张图」成为帧的函数。 */
    DISP_BADGE_NET_ON = 1u << 4
};

/**
 * 顶部常驻横条的种类。与 `badges` 分开的理由：
 *
 * 角标是「一个图标 + 点它有用」，横条是「一句给老人读的说明」。
 * 静音与麦克风故障共用同一个位置、同一套几何（ui_geom.h），但文案不同；
 * 而它们**都不是场景** —— 静音时照片照常展示（PRD §3.4「提示不切断画面」），
 * 所以不能占用 scene / title / text 这三个既能被别的域写、又会被独占态吞掉的字段。
 *
 * 取值即优先级：chip 越大越优先展示（故障要先说，因为静音用户能自己改，故障不能）。
 */
typedef enum {
    DISP_STRIP_NONE = 0,   /* 无横条 */
    DISP_STRIP_MUTE,       /* 麦克风已关闭 · 点 M 开启 */
    DISP_STRIP_MIC_FAULT,  /* 麦克风不可用 · 请重启相框 */
    /* 长按进度（v1.2）：用户按住屏幕满 1.2s 就出现，松手即消失。
     * 优先级最高 —— 它是**对用户正在做的动作**的即时回应，被「麦克风已关闭」
     * 顶掉的话，用户会以为长按没生效而松手。 */
    DISP_STRIP_UNBIND,
    /* V1.9 T34b（A4）：S4「初始化完成但从未连上」。**最低优先级** ——
     * 只有没有长按 / 麦克风故障 / 静音时才出现；S3（连过又掉线）刻意不出这条，
     * 否则「还没连上」是假话，而「已断开」又撞 A4 禁写。 */
    DISP_STRIP_WIFI_NOT_CONNECTED
} disp_strip_t;

/*
 * 横条文案（两条，与 disp_strip_t 的「无 / 已静音 / 故障」三态一一对应）。
 *
 * 放在这里而不是渲染层：文案由 PRD §6 的 #10 / #11 唯一决定，而「同一个状态在两处
 * 各写一句」正是两句话迟早不一致的来源。横条只有 32px 高、一行字，所以大字与副行
 * 用「·」并成一句（PRD 里是大字/副行两行，但屏上横条只有一行位置）。
 * 约束（PRD §6）：不出现实现词、后半句给「下一步动作」。
 */
#define DISP_STR_MUTE      "麦克风已关闭 · 点 M 开启"
#define DISP_STR_MIC_FAULT "麦克风不可用 · 请重启相框"
/* 长按提示。用户不可能"猜到"相框支持长按，所以这一句只起「你已经按对了一半」的作用：
 * 说清**还要继续按**，而不是解释长按能干什么（那由弹窗说）。 */
#define DISP_STR_UNBIND    "继续按住 · 3 秒后解除绑定"
/* 降级角标文案（PRD §6 #12：角标，不是正文）。设计文件表里只说「两个文案宏」，
 * 这条是同一张 PRD 文案表第 12 行的落地，取名与前两条同族，T03 不必再自造字面量。 */
#define DISP_STR_DEGRADED  "结果可能不准"
/* A4：只用于 S4（非 BOOT 且从未连上）。复用顶部横条同一几何、同一 20 号字，
 * 不新增控件；常驻随状态、不淡出（disp_policy 是纯函数，不引入计时器输入）。 */
#define DISP_STR_WIFI_NOT_CONNECTED "还没连上 Wi-Fi · 点灰色图标连接"

/** 辅助灯：颜色不是唯一载体，灯全灭时屏幕语义必须完整 */
typedef struct {
    bool     on;
    uint8_t  r;
    uint8_t  g;
    uint8_t  b;
    uint16_t period_ms; /* 0 = 常亮，>0 = 呼吸周期 */
} disp_led_t;

/** 渲染计划。全定长、可整体拷贝，供差异比较与日志自检 */
typedef struct {
    disp_main_t  main;
    disp_photo_t photo;
    uint8_t      badges;      /* DISP_BADGE_* 位掩码 */
    bool         show_title;
    bool         show_text;
    bool         show_progress; /* 百分比数字；进度环由 main==OTA 决定 */
    uint8_t      progress;      /* 0~100 */
    uint8_t      entry_len;     /* 0~6，仅 main==PAIR 有意义 */
    /**
     * 已输入的码字符（'\0' 结尾）。仅 main==PAIR 有意义。
     *
     * 只给 entry_len 时渲染层只能把格子涂成实心白块 —— 用户输了 1 还是 9 完全一样，
     * 输错一位也无从核对。码字符必须进帧，因为渲染层不许反查 pair_flow（分层红线）。
     * ⚠️ 必须进 disp_frame_equal()：否则第 2 位和第 3 位字符不同、位数相同时
     * 帧比较判定「无变化」，屏上停在上一个数字。
     */
    char         entry[UI_MODEL_ENTRY_MAX + 1];
    /**
     * 候选缩略图条。只有照片画面上才出现，且张数 >1 才出现 ——
     * 单张结果直接铺满，屏幕上放一条只有一个格子的条子只会让人以为能点。
     */
    bool         show_strip;
    uint8_t      cand_count;    /* 候选总张数，show_strip 为真时有效 */
    /**
     * 候选条当前页（已 clamp）。页码本身归 app_cand（display 与 touch 必须同一个值），
     * 但**必须进帧**：否则翻页时 cand_count 没变，帧比较判定"无变化"，
     * 用户滑了半天屏上还是第一页。
     */
    uint8_t      strip_page;
    /**
     * 配对键盘是否接受按键。在途（等 claim）/ 冷却（猜码锁定）时为 false，键盘置灰。
     * 不置灰的话用户按了没反应，只会以为触屏坏了 —— 而真实原因要等 15s 或 60s 才结束。
     */
    bool         keypad_enabled;
    disp_led_t   led;
    bool         backlight;      /* 兼容旧调用方：等价 backlight_pct > 0 */
    /** 实际背光等级计划：0=熄屏，25=夜间低亮，100=正常。 */
    uint8_t      backlight_pct;
    /**
     * 顶部常驻横条（静音 / 麦克风故障）。
     *
     * 为什么是一个独立字段而不是「有就覆盖 text」：静音横条必须常驻、且**不切断照片**
     * （PRD §3.4）；而 `text` 属于正文，会被独占态（PAIR / OTA）吞掉、也会被
     * 「网络断开」这类横幅顶掉。混用会导致「关了麦，配对界面上就看不见这个事实」。
     *
     * ⚠️ 本字段**必须进 disp_frame_equal()**（T03 接渲染时一并加）：
     * 它不进帧，用户点角标切换静音后 cand_count / scene 都没变，帧比较判定「无变化」，
     * 横条就永远不出现 / 永远不消失 —— 而屏上唯一能解释「为什么喊它没反应」的
     * 就是这条横条。
     */
    disp_strip_t strip_hint;
    /**
     * V1.9 A8/A13：Wi-Fi 覆盖页处于扫描态（SCENE_WIFI_SCAN：搜索中 / 没找到 /
     * 出问题）。display 据此显示 / 隐藏「再扫一次」按钮；touch 的命中不读帧
     * （scene + 同一块几何即可），但**必须进 disp_frame_equal()**：从「搜索中」
     * 变成「没找到」时 text 变了、本字段若漏比，按钮的显隐切换就传不到渲染层。
     */
    bool         wifi_scan;
} disp_frame_t;

/** 环境（硬件与用户设置），不来自事件总线 */
typedef struct {
    bool    panel_ready; /* LVGL + RGB 面板已初始化 */
    bool    first_frame; /* 首帧已画完：背光只在之后点亮，避免上电花屏 */
    bool    led_enabled;    /* 辅助灯总开关（夜间/隐私可关） */
    bool    led_force_off;  /* 夜间熄屏强制关辅助灯 */
    bool    screen_off;     /* 夜间熄屏：背光全关（优先于 night_dim） */
    bool    night_dim;      /* 夜间唤醒低亮，背光 25% */
    uint8_t cand_page;      /* app_cand_page() 的现读值；无条时忽略 */
    /**
     * 选择态（`app_cand_selecting()` 的现读值）。
     *
     * 条子出不出现由「意图」决定而不是「有几张」：只按张数判，
     * 搜过一次之后条子就再也不会退场（点选不退、无人再搜就永远遮着底部 1/5）。
     * 放 env 而不是快照：它和 cand_page 一样是渲染输入，不是业务数据。
     */
    bool cand_selecting;
    /** A04：本帧是否有未消费的新照提示（由 EV_NEW_PHOTO_HINT 置位，disp_policy 折算角标） */
    bool new_photo_hint;
    /** 提示仲裁输入：用户操作中 / 免打扰。两者都不切场景，只决定角标还是静默 */
    bool hint_busy;
    bool hint_quiet;
} disp_env_t;

/**
 * A04 提示仲裁（纯函数）：
 *   - 常态       → 角标提示，提示被消费（keep=false）；
 *   - 操作中     → 只入缓存 + 角标（keep=true），不切画面、不覆盖正文；
 *   - 免打扰     → 静默（keep=true），资产仍照常入库与轮播，只是不提示。
 * 返回是否要在屏上点亮角标；*out_keep 告诉调用方这条提示是否留到下一帧。
 */
typedef enum {
    DISP_HINT_NONE = 0,
    DISP_HINT_BADGE,
    DISP_HINT_SILENT
} disp_hint_t;

disp_hint_t disp_hint_plan(bool busy, bool quiet, bool *out_keep);

/**
 * A09 竖屏配对布局（纯算术）：两张 L1 左右拼版，**零二次缩放、不改 L1 尺寸**。
 * 只有两张尺寸相同且并排宽度高度都放得下才返回 pair=true；
 * 无配对 / 只有一张 / 解码失败（w=h=0）由调用方回退完整适配单张。
 */
typedef struct {
    bool     pair;      /* 是否左右拼版 */
    int16_t  x0;        /* 左图左上角 x */
    int16_t  x1;        /* 右图左上角 x */
    uint16_t w;         /* 每图原宽（不缩放） */
    uint16_t h;         /* 每图原高（不缩放） */
} disp_pair_layout_t;

disp_pair_layout_t disp_pair_layout(uint16_t screen_w, uint16_t screen_h,
                                    uint16_t aw, uint16_t ah,
                                    uint16_t bw, uint16_t bh);

/**
 * 解析出「照现在的状态，屏幕上该是什么」。
 *
 * snap / state / env 任一为 NULL 时按「最保守」处理（BOOT + 无照片 + 背光关），
 * 不返回错误码：渲染循环每帧都调，让它有机会返回错误只会逼出「忘了判返回」。
 */
disp_frame_t disp_policy_resolve(const ui_model_snapshot_t *snap,
                                 const app_state_t         *state,
                                 const disp_env_t          *env);

/**
 * 两份计划是否等价 —— 用来决定「要不要重绘」。
 *
 * 刻意逐字段比，不用 memcmp：结构体有对齐填充，未初始化或来自不同编译单元的
 * 填充字节可能不同，memcmp 会让每一帧都判定为「变了」，30fps 无脑重绘。
 */
bool disp_frame_equal(const disp_frame_t *a, const disp_frame_t *b);

#ifdef __cplusplus
}
#endif
