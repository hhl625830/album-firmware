/**
 * app_state.h — 设备运行态快照（开发文档 §1.2 app_core 契约 / §2.5 遥测字段）
 *
 * 只做定长值拷贝：get 返回整块快照，set 整块替换，永不返回内部指针。
 * 字段写者唯一（每个字段只有一个域负责写），跨域只能经事件总线通知。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 屏幕场景 ID：设备状态一律用屏幕元素表达，颜色不作为唯一载体 */
typedef enum {
    SCENE_BOOT = 0,   /* 启动自检 */
    SCENE_IDLE,       /* 待机 */
    SCENE_PHOTO,      /* 展示检索到的照片 */
    SCENE_LISTENING,  /* 已唤醒，拾音中 */
    SCENE_THINKING,   /* 检索中 */
    SCENE_EMPTY,      /* not_found / 降级 */
    SCENE_NET_CONFIG, /* 配网引导 */
    SCENE_OTA,        /* 升级中 */
    SCENE_FAULT,      /* 故障提示 */
    SCENE_PAIR,       /* 输入配对码（与 NET_CONFIG 分开：配网完了还要配对，
                         混成一个场景会让用户以为 Wi-Fi 又断了） */
    /* ---- v1.1 追加：语音链路的 4 个新落点。只追加，不改既有值 ---- */
    SCENE_VOICE_RECORDING, /* 我在听 / 说完等一下（与 LISTENING 的唯一差别是副行） */
    SCENE_ERR_ASR,         /* 没听清 / 请再说一次 */
    SCENE_ERR_NET,         /* 网络不太好 / 请再说一次 */
    SCENE_OFFLINE,         /* 没有联网 / 请先连上家里的 Wi-Fi */
    /* ---- v1.2 追加：设备端解绑的确认弹窗。只追加，不改既有值 ---- */
    SCENE_CONFIRM_UNBIND,  /* 「解除绑定？」两个按钮。不可撤销，所以必须两步 */
    /* ---- v1.3 T04 追加：SET 短按出的绑定二维码页。只追加，不改既有值 ---- */
    SCENE_BIND_QR,         /* lv_qrcode + 热点名；载荷来自 app_state.qr_payload，SN 空则不进本场景 */
    /* ---- V1.9 T35 追加：设备端 Wi-Fi 配网覆盖页。只追加，不改既有值 ---- */
    SCENE_WIFI_SCAN,       /* 正在搜索 / 搜索失败（失败文案走 title/text） */
    SCENE_WIFI_LIST,       /* 扫描结果列表（SSID + RSSI） */
    SCENE_WIFI_PASS,       /* 密码输入页（自绘键盘、掩码） */
    SCENE_WIFI_CONNECT     /* 连接中（保留退出出口） */
} app_scene_id_t;

typedef enum {
    STATE_COUNTER_AUDIO_OVERFLOW = 0,
    STATE_COUNTER_WAKE,
    STATE_COUNTER_FALSE_WAKE,
    STATE_COUNTER_SD_FAULT,
    /* ---- v1.1 追加：P0-11 的遥测项，全部落既有快照字段（不新增任务） ---- */
    STATE_COUNTER_WAKE_IGNORED_BUSY, /* 上传/录音/驻留期再喊唤醒词被忽略 */
    STATE_COUNTER_ASR_EMPTY,         /* 识别为空（asr.status=empty） */
    STATE_COUNTER_ASR_MS_SUM,        /* ASR 毫秒累加 */
    STATE_COUNTER_SEARCH_MS_SUM,     /* 检索毫秒累加 */
    STATE_COUNTER_E2E_MS_SUM,        /* 端到端毫秒累加（录音结束 → 照片画上屏） */
    STATE_COUNTER_E2E_N,             /* 完成轮数：既是均值分母，也是「丢样本」的探测器 */
    STATE_COUNTER_MAX
} app_state_counter_t;

/**
 * 该场景是否「独占正文」—— 独占态下，低优先级的横幅文案不许覆盖标题/正文。
 *
 * 为什么需要：ui_model 的 set_text 原来是**无条件覆盖**。于是配对界面（正文 = 配对指令，
 * 屏幕画 6 个格子）遇到 EV_NET_DOWN 就变成「6 个格子 + 正在重连」，用户不知道还能不能
 * 输码；OTA 界面的「升级中」被顶掉后，进度环就成了无说明的转圈。
 *
 * 只把 PAIR / OTA 定为独占：
 *   - FAULT 相反 —— 故障页正需要「网络断开」这类原因来覆盖泛化文案；
 *   - NET_CONFIG 本来就没网，网络状态文案在那里没有信息量；
 *   - 独占态自己要写的文案（配对进度）由调用方带 force 绕过。
 *
 * v1.1 新增的 4 个语音场景（RECORDING / ERR_ASR / ERR_NET / OFFLINE）**一律不独占**：
 * 它们都是短驻提示（3s / 6s），被「网络断开 / 正在重连」这类横幅顶掉是可接受的 ——
 * 两条都是真话。真正需要「不被顶掉」的静音/故障横条走 disp_frame_t.strip_hint，
 * 不占正文，因此不需要进这张表。
 *
 * 场景态的优先级放在 app_core 而不是 app_ui_model：app_display 也要用同一套判断，
 * 而 display 依赖 ui_model、反向依赖会成环。
 */
static inline bool app_scene_owns_text(app_scene_id_t scene)
{
    /* CONFIRM_UNBIND 也独占：弹窗自己的「解除绑定？」被一条「网络断开」顶掉，
     * 用户就会看着一个没有问题的按钮点下去 —— 而这是不可撤销的操作。 */
    return scene == SCENE_PAIR || scene == SCENE_OTA || scene == SCENE_CONFIRM_UNBIND;
}

/**
 * 是否为 Wi-Fi 配网覆盖页（SCAN/LIST/PASS/CONNECT）。
 *
 * Q5 的两条硬约束都靠它：app_photo 判「轮播是否仍在看照片」、
 * app_ui_model 判「EV_PHOTO_READY/FAIL 是否允许抢场景」。V1.9 的返回出口也靠它：
 * app_touch 只在覆盖页把右上角解释成「返回」，照片页同一位置仍是 Wi-Fi 角标。
 * 场景表只在这里维护，消费者不得各写一份 —— 漏一处就是「配网时被踢回照片」、
 * 「轮播被冻结」或「进得去出不来」。
 */
static inline bool app_scene_is_wifi_overlay(app_scene_id_t scene)
{
    return scene == SCENE_WIFI_SCAN || scene == SCENE_WIFI_LIST ||
           scene == SCENE_WIFI_PASS || scene == SCENE_WIFI_CONNECT;
}

/**
 * 当前场景是否显示 Wi-Fi 角标（以及 S4「还没连上 Wi-Fi」横条）。
 *
 * **单一真源**：display（画不画）与 touch（判不判命中）都只调这一个函数，
 * 不得各自枚举场景。两处各写一份的后果是「页面看不见角标，点那个位置却进扫描」——
 * 隐形入口比点了没反应更难查，也不会报错。
 *
 * false：
 *   - SCENE_BOOT：初始化未完成，net_up 还是初值，画了就是误报（S1）；
 *   - SCENE_NET_CONFIG / SCENE_PAIR / SCENE_BIND_QR：页面自带标题；
 *   - Wi-Fi 覆盖页：复用 app_scene_is_wifi_overlay() 判定，避免在角标
 *     可见性与返回键可见性两处各维护一份 SCENE_WIFI_* 清单。
 * true：其余场景（照片 / 待机 / 故障提示等）。
 *
 * header-only：不新增 .c、不改 CMake、不改分层允许表；scene→可见性是场景语义，
 * 不是矩形几何，所以不放进 ui_geom。
 */
static inline bool app_scene_shows_wifi_badge(app_scene_id_t scene)
{
    if (app_scene_is_wifi_overlay(scene)) {
        return false;
    }
    switch (scene) {
    case SCENE_BOOT:
    case SCENE_NET_CONFIG:
    case SCENE_PAIR:
    case SCENE_BIND_QR:
        return false;
    default:
        return true;
    }
}

static inline bool app_scene_is_wifi_list(app_scene_id_t scene)
{
    return scene == SCENE_WIFI_LIST;
}

/**
 * 是否为扫描态页（SCENE_WIFI_SCAN：搜索中 / 没找到 / 出问题都共用这一页，
 * 具体文案由 ui_model 的 title/text 区分）。
 *
 * 用途：app_touch 只在扫描态把屏幕中部解释成「再扫一次」—— 列表页 / 密码页
 * 同一坐标是列表行 / 键盘，不能误触发重扫。与 app_scene_is_wifi_list 同一套
 * 「场景语义归 app_core」的纪律，touch 侧不得自己枚举 SCENE_WIFI_*（门禁检查）。
 */
static inline bool app_scene_is_wifi_scan(app_scene_id_t scene)
{
    return scene == SCENE_WIFI_SCAN;
}

static inline bool app_scene_is_wifi_password(app_scene_id_t scene)
{
    return scene == SCENE_WIFI_PASS;
}

/** 当前场景是否应继续轮播：照片页与配网覆盖页都算「在看照片」（Q5）。 */
static inline bool app_scene_watches_photo(app_scene_id_t scene)
{
    return scene == SCENE_PHOTO || app_scene_is_wifi_overlay(scene);
}

#define APP_FW_VERSION_MAX 32   /* esp_app_desc_t::version 上限 32 字节 */
#define APP_RESET_REASON_MAX 16
#define APP_ASSET_ID_MAX    40  /* asset_id 为 uuid 36 + NUL */

typedef struct {
    uint8_t  scene;      /* app_scene_id_t */
    bool     net_up;
    int64_t  net_connected_at_us; /* 本次变为在线的单调时钟时间；仅在 net_up 时有效 */
    /**
     * 本次开机以来**曾经连上过**。
     *
     * 为什么需要它：Wi-Fi 从开机到拿到 IP 要 1~4 秒，这段时间 `net_up` 是 false，
     * 但它不是「断网」而是「还没连上」。屏幕上照实画就会出现「每次开机先闪一个
     * 灰色 wifi 图标，几秒后消失」—— 用户读到的是「这机器有点毛病」。
     * 断网角标只在 `net_ever_up && !net_up` 时点亮：先连上、再掉线，那才是真断网。
     */
    bool     net_ever_up;
    /**
     * 是否已绑定家庭（device_id + secret 都在 NVS）。写者唯一：app_net。
     *
     * 为什么进快照：ui_model 分层上不能依赖 app_net，而「已绑定态按 SET 短按
     * 不许出二维码」必须读得到这个事实。靠 qr_payload 非空反推不行 —— 那是
     * 「SN 可用」而不是「没绑定」，解绑后 Wi-Fi 还留着，两次采样会打架。
     * 断网角标仍走 net_ever_up && !net_up：已绑定但从没连上网是「还在连」，
     * 不是「掉线」，两者不能混成一个符号。
     */
    bool     paired;
    bool     sd_ok;
    bool     muted;
    int8_t   rssi;
    uint16_t cache_count;
    uint32_t cache_bytes;
    uint32_t sd_free_bytes;
    uint32_t search_p95_ms;
    uint32_t decode_p95_ms;
    uint32_t counter[STATE_COUNTER_MAX];
    char     fw_version[APP_FW_VERSION_MAX];
    char     reset_reason[APP_RESET_REASON_MAX];
    /* 当前展示中的 asset_id：写者唯一（app_photo），读者是 app_display / 遥测。
     * 为什么不走事件载荷：36 字节装不进 20 字节值事件；也不值得为 37 字节烧掉
     * 一个 8KB 句柄槽 —— 「现在屏上是哪张」本身就是运行态，属于这份快照。 */
    char     cur_asset_id[APP_ASSET_ID_MAX];
    /* 每次 photo 域请求展示时递增；渲染回执用它关联请求与实际画出的帧。 */
    uint32_t cur_asset_revision;
    /* 麦克风（语音入口）是否处于硬件级不可用：320KiB 录音缓冲拿不到，或 codec 无应答。
     * 与 `muted` 是两件事：muted 是**用户的选择**（可点角标恢复），
     * mic_fault 是**设备的故障**（用户只能重启）。屏上横条文案因此不同，
     * 二者同时成立时故障优先显示（用户改不动的东西要先说）。
     * 写者唯一：app_voice（voice_start 的失败分支 / 控制台自检），读者：disp_policy。 */
    bool     mic_fault;
    /**
     * 绑定二维码载荷 `LAPB1|<sn>|<nonce>|<ap_ssid>`（app_net 唯一写者）。
     *
     * 为什么进运行态快照而不是事件载荷：SN(24) + nonce(16) + 热点名(≈10) ≈ 55B，
     * 装不进 20B 值事件；为它开一个 8KB 句柄槽更不值当。屏幕每帧读快照，
     * 与 cur_asset_id 同一条通道。空串 = SN 取不到或尚未生成，**设备不许编造**。
     * 不含 Wi-Fi 密码 / 令牌 / household_id / URL。
     */
    char     qr_payload[96];
    /**
     * 绑定一次性凭证（app_net 唯一写者）：16 位小写 hex。
     *
     * 为什么单独一个字段而不是从 qr_payload 里切：nonce 有两条消费者 ——
     * 屏上二维码（未来可能换成通用小程序码，不再含 nonce）和 BLE INFO
     * （手机读它去换归属）。绑在一个会变的字符串里，改二维码格式就会
     * 静默弄坏 BLE 绑定。
     *
     * 空串 = 未生成（SN 取不到）。服务端按 5 分钟 TTL 判有效性，设备只负责
     * 「每次刷新换一个新的」，不参与过期判断。
     */
    char     bind_nonce[17];
} app_state_t;

/* 联网后白色 Wi-Fi 角标持续时长：10 秒（用户 2026-12-14 定稿，原 5 秒）。 */
#define APP_WIFI_CONNECTED_BADGE_VISIBLE_US 10000000LL

static inline bool app_wifi_connected_badge_visible(const app_state_t *state, int64_t now_us)
{
    return state != 0 && state->net_up &&
           now_us >= state->net_connected_at_us &&
           now_us - state->net_connected_at_us < APP_WIFI_CONNECTED_BADGE_VISIBLE_US;
}

/**
 * 开机首屏 / SET 短按共用的场景判据（纯函数，host 可断言）。
 *
 * 真值表（paired × qr 可用 → 场景）：
 *   false × true  → BIND_QR      未绑定，出码，用户不必摸按键
 *   false × false → NET_CONFIG   SN 取不到，只能大字引导，绝不编造码
 *   true  × *     → SCENE_IDLE   已绑定：调用方随后恢复照片；此值只表示
 *                                「这里不许出码」，不是最终画面
 *
 * 为什么 true 分支返回 IDLE 而不是「保持不变」：两处调用点的语义都是
 * 「从这里开始决定首屏」，已绑定设备由 photo_restore_last() / 当前画面接管，
 * 返回一个确定值比返回哨兵更不容易被误用成二维码页。
 */
static inline app_scene_id_t app_state_home_scene(bool paired, bool qr_available)
{
    if (paired) {
        return SCENE_IDLE;
    }
    return qr_available ? SCENE_BIND_QR : SCENE_NET_CONFIG;
}

app_err_t app_state_get(app_state_t *out);
app_err_t app_state_set(const app_state_t *in);

app_err_t app_state_set_scene(app_scene_id_t scene);
void      app_state_counter_inc(app_state_counter_t counter);

/**
 * 累加 N（不是 +1）。给 *_MS_SUM 这类毫秒求和计数器用。
 *
 * 为什么必须单独开一个而不是循环调 counter_inc()：`ASR_MS_SUM` 一次要加几百，
 * 循环进临界区 620 次等于把一次网络返回变成 620 次关中断 —— 在 prio19 的 voice
 * 任务里这是给 AFE 制造 jitter 的最短路径。饱和到 UINT32_MAX 而不是回绕：
 * 计数器回绕会让"平均 ASR 耗时"突然变成 0，看起来像性能突飞猛进。
 */
void      app_state_counter_add(app_state_counter_t counter, uint32_t delta);

/**
 * 写「麦克风是否静音」。写者唯一：app_voice::voice_set_muted()（真相 = 它自己的 s_muted）。
 *
 * 为什么必须单独一个 setter 而不是让调用方 get-modify-set：这条字段是「静音四者同源」
 * 的一半（图标 / 横条 / audio_mic_enabled() / AFE 运行态），中间任何一次整块 set 都会
 * 用别的域的旧快照把它覆盖回去。**补这个写者同时修掉一个既有缺陷**：
 * 在本次改动之前 app_state.muted 全局没有任何写者，所以 disp_policy 画的麦克风角标
 * 从来没有亮过一次（读者一直在，写者缺了）。
 */
app_err_t app_state_set_muted(bool muted);

/**
 * 写「麦克风硬件是否故障」。写者唯一：app_voice（voice_start 的降级分支）。
 * 只影响屏上的常驻横条，不影响照片、命令、OTA 等任何既有链路。
 */
app_err_t app_state_set_mic_fault(bool fault);

/** 写「当前展示中的照片」。传空串表示屏幕上没有照片（待机 / 故障） */
app_err_t app_state_set_current_asset(const char *asset_id);

/** 写存储健康度与缓存统计。写者唯一：app_storage（挂载完成、淘汰之后） */
app_err_t app_state_set_storage(bool sd_ok, uint16_t count, uint32_t bytes, uint32_t free_bytes);

/** 写绑定二维码载荷。写者唯一：app_net；传空串表示 SN 不可用（屏上不显示二维码）。 */
app_err_t app_state_set_qr_payload(const char *payload);

/** 写绑定一次性凭证（16 位 hex）。写者唯一：app_net；传空串表示未生成。 */
app_err_t app_state_set_bind_nonce(const char *nonce);

/** 写家庭绑定态。写者唯一：app_net（凭据落/清 NVS 时同步）。 */
app_err_t app_state_set_paired(bool paired);

#ifdef __cplusplus
}
#endif
