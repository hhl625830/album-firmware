/**
 * app_ui_model.c — 事件语义到界面状态的映射（开发文档 §2.2）
 *
 * 这里只做「状态迁移 + 文案」，任何"要不要展示哪张图"的判断属于云端检索结果，
 * 模型层不得自行推断。
 */
#include "app_ui_model.h"
#include "app_core.h"
#include "app_pair_text.h"
#include "app_search.h"
#include "fault_recovery.h"
#include "wifi_kbd.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app_ui_model";

static ui_model_snapshot_t s_snapshot;
static portMUX_TYPE        s_lock = portMUX_INITIALIZER_UNLOCKED;

/**
 * 确认弹窗出现之前的那一页（EV_UI_UNBIND_ASK 写、用户点「取消」时读）。
 * 只在 ui_model 内部流转：它不属于运行态（没人需要从外部知道），
 * 也不是快照字段（快照要能被整体拷走做遥测，这个不行）。
 */
static app_scene_id_t      s_prev_scene = SCENE_IDLE;

/**
 * 故障提示的最短可见窗口 + 一次性定时器。
 * 定时器回调**只发事件**，不碰 scene / LVGL：场景的唯一写者始终是 ui_model。
 */
static fault_recovery_t    s_fault;
static esp_timer_handle_t  s_fault_timer = NULL;

/* V1.9 T35：扫描列表是 UI 瞬态，固定 12×40B，一次性从 PSRAM 取。
 * 不放进 ui_model_snapshot_t（每帧拷贝 480B 白烧），display 通过 accessor 逐条读。 */
static app_wifi_ap_t      *s_wifi_ap;
static uint8_t             s_wifi_count;
static uint8_t             s_wifi_psk_len;
/* 当前选中的 SSID（V1.9 A9/A12：密码页标题与失败提示都要说出在连哪个、保留的是哪个）。
 * 写者唯一 = 本文件（EV_WIFI_SELECT 时按同一下标从 s_wifi_ap 取），不跨任务读。 */
static char                s_wifi_ssid[33];

/** 配网覆盖页期间 EV_PHOTO_READY 只刷新 asset，不许抢场景（Q5 硬约束）。
 *  场景判定复用 app_state.h 的单一真源，不在本文件再枚举 WIFI_*。 */
static bool wifi_overlay_active(void)
{
    taskENTER_CRITICAL(&s_lock);
    const bool on = app_scene_is_wifi_overlay(s_snapshot.scene);
    taskEXIT_CRITICAL(&s_lock);
    return on;
}

/* 恢复路径在本文件后段定义；这里先声明，避免把事件/定时器辅助函数拆到别的文件。 */
static void set_scene(app_scene_id_t scene);
static void set_text(const char *title, const char *text);
static void refresh_asset_from_state(void);

static uint32_t fault_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void fault_timer_cb(void *arg)
{
    (void)arg;
    uint32_t token = 0U;
    taskENTER_CRITICAL(&s_lock);
    token = fault_recovery_token(&s_fault);
    taskEXIT_CRITICAL(&s_lock);

    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = EV_UI_FAULT_RECOVER;
    ev.len = (uint16_t)sizeof(ev.p.u32);
    ev.p.u32 = token;
    (void)app_event_post(&ev); /* 队列满是降级项：恢复失败还有事件通道重试路径 */
}

/** 进入故障窗口：代际 +1，重新计时，并重启一次性定时器。 */
static void fault_mark_enter(void)
{
    uint32_t token = 0U;
    taskENTER_CRITICAL(&s_lock);
    token = fault_recovery_enter(&s_fault, fault_now_ms());
    taskEXIT_CRITICAL(&s_lock);

    if (s_fault_timer != NULL) {
        (void)esp_timer_stop(s_fault_timer);
        (void)esp_timer_start_once(s_fault_timer, (uint64_t)APP_FAULT_VISIBLE_MS * 1000U);
    }
    APP_LOGI(TAG, "fault_visible", "token=%u ms=%u", (unsigned)token,
             (unsigned)APP_FAULT_VISIBLE_MS);
}

/** 离开故障窗口：先取消代际，再走既有 scene 通道回照片，并清掉故障文案。 */
static void fault_restore_photo(const char *reason)
{
    taskENTER_CRITICAL(&s_lock);
    fault_recovery_cancel(&s_fault);
    taskEXIT_CRITICAL(&s_lock);
    if (s_fault_timer != NULL) {
        (void)esp_timer_stop(s_fault_timer);
    }
    refresh_asset_from_state();
    set_scene(SCENE_PHOTO);
    set_text("", "");
    APP_LOGI(TAG, "fault_recovered", "reason=%s", reason);
}

static const app_event_id_t s_subscribed[] = {
    EV_NET_UP,          EV_NET_DOWN,        EV_NET_PROV_NEEDED,
    EV_VOICE_WAKE,      EV_VOICE_LISTENING, EV_VOICE_MUTED,
    /* v1.1 语音链路：录音中 / 本轮结束 / 没听清 / 网络不好 / 没有联网。
     * 少了这几条，「关了麦 / 说完了 / 上传失败」在屏上就是一片空白 */
    EV_VOICE_RECORDING, EV_VOICE_IDLE,      EV_VOICE_ERR_ASR, EV_VOICE_ERR_NET,
    EV_VOICE_OFFLINE,
    EV_SEARCH_START,    EV_SEARCH_RESULT,   EV_SEARCH_NOT_FOUND, EV_SEARCH_DEGRADED,
    EV_PHOTO_READY,     EV_PHOTO_LOADING,   EV_PHOTO_FAIL,
    EV_OTA_PROGRESS,    EV_OTA_FAILED,      EV_OTA_ROLLED_BACK,
    EV_SD_FAULT,        EV_CACHE_LOW_SPACE,
    EV_PAIR_PROGRESS,   EV_PAIR_BOUND,
    /* v1.2 设备端解绑：长按进度 → 弹窗 → 选择。三条都只是「屏幕该说什么」，
     * 真正清凭据的是 app_net（它也订阅 EV_UI_UNBIND_CHOICE） */
    EV_UI_UNBIND_HOLD,  EV_UI_UNBIND_ASK,   EV_UI_UNBIND_CHOICE,
    /* 开发期场景预览：只有本订阅者，不碰网络/语音/轮询 */
    EV_UI_DEBUG_SCENE,
    /* v1.3 T04：SET 短按出绑定二维码。只切场景 + 文案，不联网、不产生命令 */
    EV_UI_SHOW_QR,
    /* 故障提示最短可见时长到期（由本模块的一次性定时器投递） */
    EV_UI_FAULT_RECOVER,
    /* V1.9 T34：未绑定设备点灰标 → 回原配网引导（不进扫描） */
    EV_UI_PROV_HINT,
    /* V1.9 T35：灰标打开 → 先画搜索态；扫描结果 / 失败 / 退出覆盖页 */
    EV_UI_WIFI_OPEN,
    EV_WIFI_SCAN_RESULT,
    EV_WIFI_SCAN_FAILED,
    EV_WIFI_SELECT,
    EV_WIFI_KEY,
    EV_WIFI_CONNECT_RESULT,
    EV_WIFI_CLOSE,
};

/**
 * 写标题/正文。
 *
 * `force` 只给场景自己的文案用（配对进度）：它先切 scene 再写 text，此时 scene 已
 * 是独占态，不 force 会把自己的话也吞掉。
 *
 * 非 force 的写入在独占态（PAIR / OTA）下被丢弃 —— 否则配对界面会变成
 * 「6 个格子 + 正在重连」，OTA 界面的「升级中」也会被断网横幅顶掉。
 * 断网在配对界面上并不消失：它由 display 的 NET 角标表达（见 disp_policy.h）。
 */
static void set_text_ex(const char *title, const char *text, bool force)
{
    taskENTER_CRITICAL(&s_lock);
    if (force || !app_scene_owns_text(s_snapshot.scene)) {
        snprintf(s_snapshot.title, sizeof(s_snapshot.title), "%s", (title != NULL) ? title : "");
        snprintf(s_snapshot.text, sizeof(s_snapshot.text), "%s", (text != NULL) ? text : "");
    }
    taskEXIT_CRITICAL(&s_lock);
}

static void set_text(const char *title, const char *text)
{
    set_text_ex(title, text, false);
}

/* ---------------------------------------------------------------------------
 * V1.9 A9/A12：密码页 / 失败页文案要带所选 SSID。
 *
 * SSID 是外部字节（路由器可下发任意 UTF-8），按容量直接 %.*s 截断可能切在一个
 * 多字节字符中间 —— 屏上就是方块。这里按容量拷，截断点回退到字符边界。
 * ------------------------------------------------------------------------- */
static void wifi_label_join(char *dst, size_t cap, const char *prefix,
                            const char *ssid, const char *suffix)
{
    if (dst == NULL || cap == 0U) {
        return;
    }
    size_t n = 0U;
    if (prefix != NULL) {
        for (size_t i = 0U; prefix[i] != '\0' && n + 1U < cap; i++) {
            dst[n++] = prefix[i];
        }
    }
    if (ssid != NULL) {
        const size_t suf_len = (suffix != NULL) ? strlen(suffix) : 0U;
        const size_t budget = (n + suf_len + 1U < cap) ? (cap - 1U - n - suf_len) : 0U;
        size_t m = 0U;
        while (ssid[m] != '\0' && m < budget) {
            m++;
        }
        if (ssid[m] != '\0') {
            /* 被截断且下一字节是续字节（10xxxxxx）→ 最后那个字符只拷了一半，
             * 回退到它的前导字节之前。 */
            while (m > 0U && ((uint8_t)ssid[m] & 0xC0U) == 0x80U) {
                m--;
                if (((uint8_t)ssid[m] & 0xC0U) != 0x80U) {
                    break;
                }
            }
        }
        for (size_t i = 0U; i < m; i++) {
            dst[n++] = ssid[i];
        }
    }
    if (suffix != NULL) {
        for (size_t i = 0U; suffix[i] != '\0' && n + 1U < cap; i++) {
            dst[n++] = suffix[i];
        }
    }
    dst[n] = '\0';
}

/* 密码页标题（A9：标题必须含 SSID；输入过程中标题同样保留 SSID，
 * 否则输第一位后 SSID 就消失 —— 用户确认不了自己在给哪个网输密码）。 */
static void wifi_pass_title(char *dst, size_t cap)
{
    if (s_wifi_ssid[0] != '\0') {
        wifi_label_join(dst, cap, "输入密码 · ", s_wifi_ssid, NULL);
    } else {
        wifi_label_join(dst, cap, "输入密码", NULL, NULL);
    }
}

static void set_scene(app_scene_id_t scene)
{
    /* 未绑定期间配对页独占屏幕。
     *
     * 这不是"美化"：开机时 net_init 会发 EV_NET_PROV_NEEDED、ota_init 拉不到清单会发
     * EV_OTA_FAILED，两者都在配对页之后到达，于是用户刚看到键盘就被顶成一句
     * 「升级失败」—— 屏幕上再无一处可点。而这两个事件在没网、没绑定的设备上
     * 都是**必然**发生的常态，不该抢屏。
     *
     * 放行 IDLE 是因为 EV_PAIR_BOUND 走的是它；配对过程中的失败由 EV_PAIR_PROGRESS
     * 的 result 文案表达，不需要切场景。
     *
     * 放行 NET_CONFIG 是因为**配网比输码更前置**：没有 Wi-Fi 的相框提交 6 位码必然
     * 失败（真机上就是敲完一遍收到「网络不通」），这时屏上该出现的是"去配网"，
     * 不是键盘。配对任务自己也不在未配网时发 EV_PAIR_PROGRESS，两处口径一致。 */
    taskENTER_CRITICAL(&s_lock);
    if (s_snapshot.scene == SCENE_PAIR && scene != SCENE_PAIR && scene != SCENE_IDLE &&
        scene != SCENE_NET_CONFIG) {
        taskEXIT_CRITICAL(&s_lock);
        return;
    }
    s_snapshot.scene = scene;
    taskEXIT_CRITICAL(&s_lock);
    (void)app_state_set_scene(scene);
}

/**
 * 外部请求切场景（装配层 / display）。
 *
 * 存在的理由：`app_state.scene` 与 `s_snapshot.scene` 曾经是两个写者，
 * `display_show_scene()` 只写前者，而渲染读的是后者 —— 结果是「调了切场景、
 * 屏上没反应」，开机永远停在 BOOT 页就是这么来的。场景的唯一入口收到这里。
 */
app_err_t ui_model_set_scene(app_scene_id_t scene)
{
    set_scene(scene);
    return APP_OK;
}

/**
 * 「屏上是哪张」只有一个来源：app_photo 写的 app_state.cur_asset_id。
 * 加载中 photo 把它置空，于是这里读到的就是空 —— 不需要第二套「正在加载哪张」的状态。
 */
static void refresh_asset_from_state(void)
{
    app_state_t st;
    if (app_state_get(&st) != APP_OK) {
        return;
    }
    taskENTER_CRITICAL(&s_lock);
    snprintf(s_snapshot.asset_id, sizeof(s_snapshot.asset_id), "%s", st.cur_asset_id);
    taskEXIT_CRITICAL(&s_lock);
}

app_err_t ui_model_init(void)
{
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    s_snapshot.scene = SCENE_BOOT;
    fault_recovery_init(&s_fault);

    /* 扫描列表固定表：12×40B=480B，PSRAM 一次分配。失败只降级为「列表画不出」，
     * 不阻断开机；result 事件到达时若表为空会退化为 SCAN_FAILED。 */
    s_wifi_count = 0U;
    s_wifi_psk_len = 0U;
    s_wifi_ssid[0] = '\0';
    if (s_wifi_ap == NULL) {
        s_wifi_ap = heap_caps_calloc(APP_WIFI_SCAN_MAX, sizeof(app_wifi_ap_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_wifi_ap == NULL) {
            APP_LOGW(TAG, "wifi_list_alloc_fail", "bytes=%u",
                     (unsigned)(APP_WIFI_SCAN_MAX * sizeof(app_wifi_ap_t)));
        }
    }

    /* 只建一次，后续每次进入 FAULT 复用同一个一次性定时器（stop + start_once）。
     * 创建失败不阻断 UI：仍可由 EV_PHOTO_READY / 触摸 / 新命令提前退出故障页，
     * 只是失去「无人操作时超时自愈」这一层保障，日志里必须看得见降级。 */
    const esp_timer_create_args_t fault_args = {
        .callback = fault_timer_cb,
        .arg = NULL,
        .name = "ui_fault_recover",
    };
    if (esp_timer_create(&fault_args, &s_fault_timer) != ESP_OK) {
        s_fault_timer = NULL;
        APP_LOGW(TAG, "fault_timer_create_fail", "degrade=no_auto_recover");
    }

    for (size_t i = 0; i < sizeof(s_subscribed) / sizeof(s_subscribed[0]); i++) {
        const app_err_t err = app_event_subscribe(s_subscribed[i], ui_model_on_event, NULL);
        if (err != APP_OK) {
            APP_LOGE(TAG, "subscribe_fail", "id=%d err=%d", (int)s_subscribed[i], (int)err);
            return err;
        }
    }
    APP_LOGI(TAG, "model_ready", "subs=%u", (unsigned)(sizeof(s_subscribed) / sizeof(s_subscribed[0])));
    return APP_OK;
}

void ui_model_on_event(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL) {
        return;
    }

    /*
     * SCENE_FAULT 的出口，统一放在事件分发最前面：
     *   ① 一次性定时器投递的代际匹配事件 → 到期回照片；
     *   ② 故障页期间来的照片/触摸/新命令 → 立即回照片，随后事件自身语义照常执行。
     * 这里只做判定，真正的切场景在 fault_restore_photo()，仍走 set_scene →
     * app_state_set_scene 的既有通道，不直接调 display。
     */
    bool recover_now = false;
    const uint32_t now_ms = fault_now_ms();
    taskENTER_CRITICAL(&s_lock);
    if (ev->id == EV_UI_FAULT_RECOVER) {
        /* 必须仍在故障页才恢复：故障窗口期间用户可能点了灰标回配网引导
         * （EV_UI_PROV_HINT），此时旧定时器不能再把引导页顶成照片页。 */
        recover_now = (s_snapshot.scene == SCENE_FAULT) &&
                      fault_recovery_matches(&s_fault, ev->p.u32) &&
                      fault_recovery_due(&s_fault, now_ms);
    } else if (s_snapshot.scene == SCENE_FAULT &&
               fault_recovery_event_recovers(ev->id)) {
        recover_now = fault_recovery_active(&s_fault);
    }
    taskEXIT_CRITICAL(&s_lock);
    if (recover_now) {
        fault_restore_photo((ev->id == EV_UI_FAULT_RECOVER) ? "timeout" : "event");
    }

    /* 故障入口也集中登记：每次（重新）进入都刷新代际与可见窗口。 */
    if (fault_recovery_event_enters(ev->id)) {
        fault_mark_enter();
    }

    switch (ev->id) {
    case EV_NET_UP:
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.net_up = true;
        taskEXIT_CRITICAL(&s_lock);
        set_text("网络已连接", "");
        break;

    case EV_NET_DOWN:
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.net_up = false;
        taskEXIT_CRITICAL(&s_lock);
        set_text("网络断开", "正在重连");
        break;

    case EV_NET_PROV_NEEDED: {
        /* 配网页在手机浏览器/小程序上完成，屏幕这边只显示热点名大字提示。
         * AP 名由 app_net 经事件载荷带来（ui_model 禁止依赖 app_net）。
         *
         * 早先这里只改文字、不切场景 —— 于是开机时屏还停在 BOOT（启动页不读文字），
         * 随后又被告配对的手机端顶成键盘页，"先配网"这句话一次都没被看见过。
         * 现在场景与文字一起给，且 force 让配对页的独占作文本也让位。 */
        char apname[APP_EVENT_PAYLOAD_BYTES];
        if (ev->len > 0 && ev->len <= sizeof(apname)) {
            memcpy(apname, ev->p.raw, ev->len);
            apname[sizeof(apname) - 1] = '\0';
        } else {
            apname[0] = '\0';
        }
        if (apname[0] != '\0') {
            /* 副行只放热点名：它同时是蓝牙广播名，用户在手机的设备列表里
             * 看到的也是这串 —— 一行字对齐两处界面，比写"打开小程序"更可执行 */
            set_text_ex("用手机连上相框", apname, true);
        } else {
            set_text_ex("用手机连上相框", "在手机小程序里选相框", true);
        }
        set_scene(SCENE_NET_CONFIG);
        break;
    }

    case EV_VOICE_WAKE:
        app_state_counter_inc(STATE_COUNTER_WAKE);
        set_scene(SCENE_LISTENING);
        set_text("我在听", "");
        break;

    case EV_VOICE_LISTENING:
        set_scene(SCENE_LISTENING);
        break;

    case EV_VOICE_MUTED:
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.muted = (ev->p.i32 != 0);
        taskEXIT_CRITICAL(&s_lock);
        set_text(s_snapshot.muted ? "麦克风已静音" : "麦克风已开启", "");
        break;

    case EV_VOICE_RECORDING:
        /* VAD 起音：已经没有"请说"这一步了，用户正在说。
         * 副行「说完等一下」是**唯一的交互承诺**（PRD §6 #4），不能省：
         * 没有它，用户不知道要说多久、也不知道说完要不要按什么。 */
        set_scene(SCENE_VOICE_RECORDING);
        set_text("我在听", "说完等一下");
        break;

    case EV_VOICE_IDLE: {
        /* 本轮结束（取消 / 误唤醒超时 / 失败态驻留结束）。
         *
         * 回「上一张照片」而不是回 IDLE：用户刚才在看的图不该因为他喊了一声
         * 又没喊明白而消失 —— 那会被理解成"相框坏了，图没了"。
         * 判据只有一个：运行态里还记着哪张（app_photo 是唯一写者）。 */
        refresh_asset_from_state();
        bool has_photo = false;
        taskENTER_CRITICAL(&s_lock);
        has_photo = (s_snapshot.asset_id[0] != '\0');
        /* 降级位属于「这一次检索的结论」，本轮结束后必须清掉 ——
         * 否则角标会一直挂在之后的照片上，用户以为每张都不准 */
        s_snapshot.degraded = false;
        taskEXIT_CRITICAL(&s_lock);

        set_scene(has_photo ? SCENE_PHOTO : SCENE_IDLE);
        set_text("", "");
        break;
    }

    case EV_VOICE_ERR_ASR:
        /* PRD §6 #6：没听清 / 请再说一次。
         * 与 ERR_NET 分开是**用户可区分**的要求：一个是"我没听清你说什么"，
         * 一个是"我这边连不上"。合并成一条会让用户在网络好的时候反复换说法。 */
        set_scene(SCENE_ERR_ASR);
        set_text("没听清", "请再说一次");
        break;

    case EV_VOICE_ERR_NET:
        /* PRD §6 #7 */
        set_scene(SCENE_ERR_NET);
        set_text("网络不太好", "请再说一次");
        break;

    case EV_VOICE_OFFLINE:
        /* PRD §6 #8：给了**下一步动作**（连 Wi-Fi），不是只说"没网"。
         * 这条在唤醒命中的第一时间就会到（此时还没录音），所以用户不会白说一整句 */
        set_scene(SCENE_OFFLINE);
        set_text("没有联网", "请先连上家里的 Wi-Fi");
        break;

    case EV_SEARCH_START:
        /* 候选表由 app_cand 自己订阅同一条事件清空（它是唯一写者），
         * 本层不再插手 —— 两处各清一次只会掩盖「谁才是数据主人」。 */
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.degraded = false; /* 新一轮开始：上一次的降级位作废 */
        taskEXIT_CRITICAL(&s_lock);
        set_scene(SCENE_THINKING);
        set_text("正在查找", "");
        break;

    case EV_SEARCH_RESULT: {
        /* 不再解析候选表：候选归 app_cand。但**降级位必须在这里读** ——
         * 它是本次结果的属性，只能随结果一起来（见 snapshot.degraded 的注释）。
         * 只读 1 个字节，不复制那张 335B 的表。 */
        bool deg = false;
        if (ev->p.ptr != NULL) {
            app_ref_t *h = (app_ref_t *)ev->p.ptr;
            deg = app_search_is_degraded(app_ref_data(h), app_ref_len(h));
        }
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.degraded = deg;
        taskEXIT_CRITICAL(&s_lock);

        /* 真正的换图要等 photo 把图取下来发 EV_PHOTO_READY，
         * 停在 THINKING 就是为了不让「正在准备画面」和空照片框同时出现。 */
        set_scene(SCENE_THINKING);
        set_text("找到照片", "正在准备画面");
        break;
    }

    case EV_SEARCH_NOT_FOUND:
        set_scene(SCENE_EMPTY);
        set_text("没有找到", "换个说法再试一次");
        break;

    case EV_SEARCH_DEGRADED:
        /* ⚠️ 这是既有代码的 bug 修复点。
         *
         * 旧实现把这条事件切到 SCENE_EMPTY + 「结果可能不准确」，等于**用一张空页面
         * 覆盖掉刚拿到的候选表** —— 用户看到"不准"却看不到任何结果。
         * PRD §5 L4 的裁定是「降级降为角标」：正常出图 + 右上角标。
         *
         * 所以这条事件在 P0 里**什么都不做**（降级位改由 EV_SEARCH_RESULT 的载荷尾部
         * flags 携带）。保留 case 而不删订阅，是为了让"发出来了但没人理"这件事
         * 在代码里看得见 —— 删掉订阅会让它变成一条静默丢失的事件。 */
        break;

    case EV_PHOTO_LOADING:
        /* 点选了一张还没下载的照片：立刻把屏从「上一张」切到占位。
         * 不这么做，用户点完要盯着旧图等 1~3 秒 —— 和「点了没反应」无法区分。
         * cur_asset_id 已由 photo 置空，所以一并刷新（同一个真相来源）。 */
        refresh_asset_from_state();
        if (wifi_overlay_active()) {
            break; /* 覆盖页期间只刷新 asset，不抢场景 */
        }
        set_scene(SCENE_PHOTO);
        set_text("", "");
        break;

    case EV_PHOTO_READY: {
        /* 要显示哪张只有一个来源：photo 域写进运行态快照的 cur_asset_id。
         * 事件载荷只有 20 字节，装不下 uuid —— 别为此再造一条携带字符串的事件。 */
        refresh_asset_from_state();
        /* Q5 硬约束：配网覆盖页期间轮播仍在跑，EV_PHOTO_READY 只刷新 asset，
         * **不许 set_scene(PHOTO)** —— 否则帮忙配网的人会被一脚踢回照片页。 */
        if (wifi_overlay_active()) {
            APP_LOGI(TAG, "photo_ready_defer", "reason=wifi_overlay");
            break;
        }
        set_scene(SCENE_PHOTO);
        set_text("", "");
        break;
    }

    case EV_PHOTO_FAIL:
        /* 覆盖页期间解码失败同样不抢场景：配网界面不能被一句「照片加载失败」顶掉。 */
        if (wifi_overlay_active()) {
            APP_LOGW(TAG, "photo_fail_defer", "reason=wifi_overlay");
            break;
        }
        set_scene(SCENE_FAULT);
        set_text("照片加载失败", "请稍后重试");
        break;

    case EV_OTA_PROGRESS:
        set_scene(SCENE_OTA);
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.progress = (uint8_t)((ev->p.u32 > 100U) ? 100U : ev->p.u32);
        taskEXIT_CRITICAL(&s_lock);
        break;

    case EV_OTA_FAILED:
        set_scene(SCENE_FAULT);
        set_text("升级失败", "已保留当前版本");
        break;

    case EV_OTA_ROLLED_BACK:
        /* 上一次升级没完成，设备已退回旧版本。文案要说明"还能用"，
         * 否则用户看到故障页会以为相框坏了，而不是以为升级没成功。 */
        set_scene(SCENE_FAULT);
        set_text("升级未完成", "已回到上一版，可以正常使用");
        break;

    case EV_SD_FAULT:
        set_scene(SCENE_FAULT);
        set_text("存储卡异常", "请检查存储卡");
        break;

    case EV_CACHE_LOW_SPACE:
        set_text("存储空间不足", "正在清理旧照片");
        break;

    case EV_PAIR_PROGRESS: {
        /* 一条事件带全状态/位数/结果/已输入字符：分开成几条会因到达顺序不同拼出错误界面 */
        const uint8_t st = ev->p.raw[0];
        const uint8_t len = ev->p.raw[1];
        const uint8_t rs = ev->p.raw[2];

        /* 码字符长度由载荷长度推出，不信 raw[1]：两者不一致时以「实际带了几位」为准，
         * 否则会读到载荷之外的字节（事件体是定长 union，越界读不会崩但会读出脏字符） */
        uint8_t n = 0;
        if (ev->len > 3) {
            n = (uint8_t)(ev->len - 3);
        }
        if (n > UI_MODEL_ENTRY_MAX) {
            n = UI_MODEL_ENTRY_MAX;
        }

        taskENTER_CRITICAL(&s_lock);
        s_snapshot.entry_len = (len > UI_MODEL_ENTRY_MAX) ? UI_MODEL_ENTRY_MAX : len;
        memset(s_snapshot.entry, 0, sizeof(s_snapshot.entry));
        for (uint8_t i = 0; i < n; i++) {
            s_snapshot.entry[i] = (char)ev->p.raw[3 + i];
        }
        s_snapshot.pair_state = st;
        taskEXIT_CRITICAL(&s_lock);

        set_scene(SCENE_PAIR);
        set_text_ex("配对相框", app_pair_text((app_pair_view_state_t)st, (app_pair_view_result_t)rs), true);
        break;
    }

    case EV_PAIR_BOUND:
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.entry_len = 0;
        memset(s_snapshot.entry, 0, sizeof(s_snapshot.entry));
        taskEXIT_CRITICAL(&s_lock);
        set_scene(SCENE_IDLE);
        set_text("配对成功", "正在准备相框");
        break;

    case EV_UI_SHOW_QR: {
        /* SET 短按：只回读 app_state 里 app_net 预置的载荷，不自己拼 SN/nonce。
         * 载荷为空 = SN 取不到或未生成 → 回配网引导，**绝不编造一个二维码**。
         * 文案复用既有字面量，字库无需重生成（fonts/README.md 纪律）。
         *
         * 首屏三态的闸门：已绑定设备只认照片/断网角标，**任何路径都不许出码**。
         * 按键层（app_core）读不到绑定态，事件仍会到这里，所以拒绝必须落在
         * 这一层 —— 否则已绑定用户误触 SET 会看到自己相框的配对码，第一反应
         * 是「被解绑了」。qr_payload 空可能是 SN 暂缺，不能拿来反推绑定态。 */
        app_state_t st;
        if (app_state_get(&st) != APP_OK) {
            break;
        }
        /* 已绑定：整条 SET 出码路径作废，当前照片/断网角标一个字都不动。 */
        if (st.paired) {
            APP_LOGW(TAG, "qr_denied", "reason=paired(不打断照片)");
            break;
        }
        const app_scene_id_t want =
            app_state_home_scene(false, st.qr_payload[0] != '\0');
        set_scene(want);
        set_text_ex("用手机连上相框", "在手机小程序里选相框", true);
        break;
    }

    case EV_UI_PROV_HINT: {
        /* V1.9 T34：未绑定设备点灰标。原配网引导优先：有二维码载荷就回 BIND_QR，
         * 否则回 NET_CONFIG。这里**不触发扫描**，扫描只由 EV_UI_WIFI_OPEN（T35）开。
         * app_touch 已在 paired=false 时只发本事件，本层不再二次判断 ——
         * 事件语义就是「回引导」，即使状态在途中变了也不该顺手开扫描。 */
        app_state_t st;
        if (app_state_get(&st) != APP_OK) {
            break;
        }
        const app_scene_id_t want =
            app_state_home_scene(false, st.qr_payload[0] != '\0');
        set_scene(want);
        set_text_ex("用手机连上相框", "在手机小程序里选相框", true);
        break;
    }

    case EV_UI_WIFI_OPEN: {
        /* 灰标入口（已绑定）。app_touch 已先过 paired，这里第二道闸门：
         * 状态可能在两次读取之间变化，未绑定绝不进扫描页（A15）。 */
        app_state_t st;
        if (app_state_get(&st) != APP_OK || !st.paired) {
            APP_LOGW(TAG, "wifi_open_denied", "reason=unpaired");
            break;
        }
        /* 重扫（「再扫一次」按钮 / 再次点角标）与首次进入共用这里：
         * 清上一轮的列表条数与目标 SSID。不清的话 display 的 apply_wifi 按
         * wifi_count>0 判「列表态」，会在搜索提示同时显示旧列表；失败页也会
         * 带上一轮的 SSID。列表本体在 s_wifi_ap（PSRAM 固定表），无需搬动。 */
        taskENTER_CRITICAL(&s_lock);
        s_wifi_count = 0U;
        taskEXIT_CRITICAL(&s_lock);
        s_wifi_ssid[0] = '\0';
        set_scene(SCENE_WIFI_SCAN);
        set_text("正在搜索 Wi-Fi", "请稍后");
        break;
    }

    case EV_WIFI_SCAN_RESULT: {
        /* 句柄由总线在回调结束后 release；本回调内直接复制到自己的 PSRAM 表。
         * 先清 count 再填表，最后置 count：display 读侧不会看到半张表。 */
        app_ref_t *h = (app_ref_t *)ev->p.ptr;
        if (h == NULL || s_wifi_ap == NULL ||
            app_ref_len(h) < sizeof(app_wifi_scan_payload_t)) {
            APP_LOGW(TAG, "wifi_result_bad", "stage=ref");
            set_scene(SCENE_WIFI_SCAN);
            set_text("没找到 Wi-Fi", "再扫一次或点返回");
            break;
        }
        const app_wifi_scan_payload_t *p =
            (const app_wifi_scan_payload_t *)app_ref_data(h);
        uint8_t n = (p->count > APP_WIFI_SCAN_MAX) ? APP_WIFI_SCAN_MAX : p->count;

        taskENTER_CRITICAL(&s_lock);
        s_wifi_count = 0U;
        taskEXIT_CRITICAL(&s_lock);
        for (uint8_t i = 0U; i < n; i++) {
            s_wifi_ap[i] = p->ap[i];
        }
        taskENTER_CRITICAL(&s_lock);
        s_wifi_count = n;
        taskEXIT_CRITICAL(&s_lock);

        set_scene(SCENE_WIFI_LIST);
        set_text("Wi-Fi", "");
        APP_LOGI(TAG, "wifi_list", "count=%u", (unsigned)n);
        break;
    }

    case EV_WIFI_SCAN_FAILED: {
        /* raw[0]=0 无 AP / 1 驱动错误。两态都给「再扫一次或点返回」这条出路，
         * 否则用户对着失败页没有任何下一步（A8）。 */
        const uint8_t cls = (ev->len > 0U) ? ev->p.raw[0] : 1U;
        set_scene(SCENE_WIFI_SCAN);
        if (cls == 0U) {
            set_text("没找到 Wi-Fi", "再扫一次或点返回");
        } else {
            set_text("Wi-Fi 出问题", "再扫一次或点返回");
        }
        APP_LOGW(TAG, "wifi_scan_failed", "class=%u", (unsigned)cls);
        break;
    }

    case EV_WIFI_SELECT: {
        if (ev->len > 0U) {
            const uint8_t idx = ev->p.raw[0];
            /* 记下所选 SSID（A9 标题要看得见在连哪个 / A12 失败页要说出保留的是哪个）。
             * 从本层 PSRAM 表按同一下标取：载荷只有下标，不为文案去扩事件契约。 */
            s_wifi_ssid[0] = '\0';
            if (s_wifi_ap != NULL && idx < s_wifi_count) {
                memcpy(s_wifi_ssid, s_wifi_ap[idx].ssid, sizeof(s_wifi_ssid) - 1U);
            }
            s_wifi_psk_len = 0U;
            set_scene(SCENE_WIFI_PASS);
            char title[UI_MODEL_TITLE_MAX];
            wifi_pass_title(title, sizeof(title));
            set_text(title, "输完按确定，点返回退出");
        }
        break;
    }

    case EV_WIFI_KEY: {
        if (ev->len == 0U) {
            break;
        }
        const uint8_t key = ev->p.raw[0];
        if (key == WIFI_KEY_BKSP) {
            s_wifi_psk_len = (s_wifi_psk_len > 0U) ? (uint8_t)(s_wifi_psk_len - 1U) : 0U;
        } else if (wifi_kbd_is_printable(key)) {
            if (s_wifi_psk_len < 63U) {
                s_wifi_psk_len = (uint8_t)(s_wifi_psk_len + 1U);
            }
        } else if (key == WIFI_KEY_ESC) {
            s_wifi_psk_len = 0U;
        }
        char title[UI_MODEL_TITLE_MAX];
        wifi_pass_title(title, sizeof(title));
        if (s_wifi_psk_len > 0U) {
            char masked[32];
            snprintf(masked, sizeof(masked), "已输入 %u 位（掩码）", (unsigned)s_wifi_psk_len);
            set_text(title, masked);
        } else {
            /* 删空一个字符也回到同一句提示：退出出口必须全程可见，不能只在进页瞬间出现。 */
            set_text(title, "输完按确定，点返回退出");
        }
        break;
    }

    case EV_WIFI_CONNECT_RESULT: {
        if (!wifi_overlay_active()) {
            break;
        }
        const uint8_t cls = (ev->len > 0U) ? ev->p.raw[0] : 2U;
        s_wifi_psk_len = 0U;
        if (cls == 1U) {
            set_scene(SCENE_WIFI_PASS);
            /* A12：SSID 保留要说出是哪个 —— 只写「SSID 保留」用户并不知道保留的是谁。 */
            char sub[UI_MODEL_TEXT_MAX];
            if (s_wifi_ssid[0] != '\0') {
                wifi_label_join(sub, sizeof(sub), "", s_wifi_ssid, " · 密码已清空，请重新输入");
            } else {
                snprintf(sub, sizeof(sub), "%s", "密码已清空，请重新输入");
            }
            set_text("密码可能不对，请重试", sub);
        } else {
            set_scene(SCENE_WIFI_LIST);
            /* A13：超时回列表后出口就是点列表重选 —— 文案必须指向屏上真有的东西。 */
            char sub[UI_MODEL_TEXT_MAX];
            if (s_wifi_ssid[0] != '\0') {
                wifi_label_join(sub, sizeof(sub), "", s_wifi_ssid, " · 点列表重试，或点返回");
            } else {
                snprintf(sub, sizeof(sub), "%s", "点列表重试，或点返回");
            }
            set_text("暂时连不上这个 Wi-Fi", sub);
        }
        break;
    }

    case EV_WIFI_CLOSE: {
        /* 退出覆盖页：有上一张就回照片，否则待机（沿用 EV_VOICE_IDLE 的恢复规则）。 */
        s_wifi_ssid[0] = '\0';
        s_wifi_psk_len = 0U;
        refresh_asset_from_state();
        bool has_photo = false;
        taskENTER_CRITICAL(&s_lock);
        has_photo = (s_snapshot.asset_id[0] != '\0');
        taskEXIT_CRITICAL(&s_lock);
        set_scene(has_photo ? SCENE_PHOTO : SCENE_IDLE);
        set_text("", "");
        break;
    }

    case EV_UI_DEBUG_SCENE: {
        /* 开发期预览：直接写快照场景，**绕过 set_scene 的「配对页独占」闸门**。
         *
         * 那个闸门的目的是「配对进行中不许后台事件把键盘顶掉」。而这里正是要
         * 主动离开配对页（看排版 → 退回照片），性质相反。若走 set_scene，
         * 从 SCENE_PAIR 退到 SCENE_PHOTO 会被判为非法并静默丢弃，屏上永远停在配对页。
         *
         * 只写 scene 与文字，不动 entry / 网络 / 语音 —— 它模拟的是「屏幕状态」，
         * 不是「设备状态」。 */
        if (ev->len < 1) {
            break;
        }
        const app_scene_id_t want = (app_scene_id_t)ev->p.raw[0];
        if (want != SCENE_PAIR && want != SCENE_PHOTO) {
            break; /* 只开放这两页：其余页面有真实数据依赖，伪造出来只会误导 */
        }
        if (want == SCENE_PHOTO) {
            refresh_asset_from_state();
        }
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.scene = want;
        if (want != SCENE_PAIR) {
            s_snapshot.entry_len = 0;
            memset(s_snapshot.entry, 0, sizeof(s_snapshot.entry));
        }
        s_snapshot.title[0] = '\0';
        s_snapshot.text[0] = '\0';
        taskEXIT_CRITICAL(&s_lock);
        (void)app_state_set_scene(want);
        break;
    }

    case EV_UI_UNBIND_HOLD: {
        /* 只改一个位：横条由 disp_policy 折算，正文一个字都不动 ——
         * 用户按住屏幕时若正在看照片，照片不该被一句话盖住。 */
        const bool on = (ev->len > 0 && ev->p.raw[0] != 0);
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.unbind_hold = on;
        taskEXIT_CRITICAL(&s_lock);
        break;
    }

    case EV_UI_UNBIND_ASK: {
        /* 记住弹窗盖住的是哪一页：取消时要原样退回去。
         * 不记的话只能退到 IDLE —— 用户本来在看照片，按了「取消」照片却没了。 */
        taskENTER_CRITICAL(&s_lock);
        if (s_snapshot.scene != SCENE_CONFIRM_UNBIND) {
            s_prev_scene = s_snapshot.scene;
        }
        s_snapshot.unbind_hold = false; /* 弹窗出来了，横条该让位 */
        taskEXIT_CRITICAL(&s_lock);

        set_scene(SCENE_CONFIRM_UNBIND);
        /* 文案必须说清代价：会重新配对、照片会没。不可撤销的操作不能只问「确定吗」 */
        set_text_ex("解除绑定？",
                    "解除后需要重新配对才能使用。已下载的照片会被清除，Wi-Fi 保留。",
                    true);
        break;
    }

    case EV_UI_UNBIND_CHOICE: {
        const bool ok = (ev->len > 0 && ev->p.raw[0] != 0);
        if (ok) {
            /* 屏幕先给出「正在处理」：清凭据 + 重启要几秒，
             * 期间没有任何反馈的话用户会再按一次，而那时设备可能已经在重启路上 */
            set_text_ex("正在解除绑定", "相框会自动重启", true);
            break;
        }
        const app_scene_id_t back = s_prev_scene;
        set_scene(back);
        set_text("", "");
        break;
    }

    case EV_UI_FAULT_RECOVER:
        /* 恢复已在函数入口按代际完成；这里不重复切场景，避免旧代事件二次刷新。 */
        break;

    default:
        break;
    }
}

app_err_t ui_model_snapshot(ui_model_snapshot_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    /* 候选张数现读：cand_count 是显示决策的输入，必须是"此刻"的值。
     * 缓存一份进快照就等于给候选表造了第二个副本，两份迟早不同步。 */
    const uint8_t cand = app_cand_count();

    taskENTER_CRITICAL(&s_lock);
    *out = s_snapshot;
    out->cand_count = cand;
    out->wifi_count = s_wifi_count;
    taskEXIT_CRITICAL(&s_lock);
    return APP_OK;
}

app_err_t ui_model_wifi_ap(uint8_t index, char ssid[33], int8_t *rssi)
{
    if (ssid == NULL || rssi == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_lock);
    if (s_wifi_ap == NULL || index >= s_wifi_count) {
        taskEXIT_CRITICAL(&s_lock);
        return APP_ERR_INVALID_ARG;
    }
    memcpy(ssid, s_wifi_ap[index].ssid, sizeof(s_wifi_ap[index].ssid));
    *rssi = s_wifi_ap[index].rssi;
    taskEXIT_CRITICAL(&s_lock);
    return APP_OK;
}
