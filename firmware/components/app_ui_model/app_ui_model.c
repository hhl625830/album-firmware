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

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app_ui_model";

static ui_model_snapshot_t s_snapshot;
static portMUX_TYPE        s_lock = portMUX_INITIALIZER_UNLOCKED;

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
     * 的 result 文案表达，不需要切场景。 */
    taskENTER_CRITICAL(&s_lock);
    if (s_snapshot.scene == SCENE_PAIR && scene != SCENE_PAIR && scene != SCENE_IDLE) {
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
        /* 配网页在手机浏览器上完成，屏幕这边只显示热点名大字提示。
         * AP 名由 app_net 经事件载荷带来（ui_model 禁止依赖 app_net）。
         * force 是因为无网设备此时多半停在 PAIR 独占页 —— 而"先连哪个 Wi-Fi"
         * 比"输配对码"更前置，用户必须看得见这一步。 */
        char apname[APP_EVENT_PAYLOAD_BYTES];
        if (ev->len > 0 && ev->len <= sizeof(apname)) {
            memcpy(apname, ev->p.raw, ev->len);
            apname[sizeof(apname) - 1] = '\0';
        } else {
            apname[0] = '\0';
        }
        if (apname[0] != '\0') {
            set_text_ex("先连热点配网", apname, true);
        } else {
            set_text_ex("需要配网", "请连接相框热点", true);
        }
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
        set_scene(SCENE_PHOTO);
        set_text("", "");
        break;

    case EV_PHOTO_READY: {
        /* 要显示哪张只有一个来源：photo 域写进运行态快照的 cur_asset_id。
         * 事件载荷只有 20 字节，装不下 uuid —— 别为此再造一条携带字符串的事件。 */
        refresh_asset_from_state();
        set_scene(SCENE_PHOTO);
        set_text("", "");
        break;
    }

    case EV_PHOTO_FAIL:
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
        /* 一条事件带全状态/位数/结果：分开成三条会因到达顺序不同拼出错误界面 */
        const uint8_t st = ev->p.raw[0];
        const uint8_t len = ev->p.raw[1];
        const uint8_t rs = ev->p.raw[2];

        taskENTER_CRITICAL(&s_lock);
        s_snapshot.entry_len = (len > 6U) ? 6U : len;
        s_snapshot.pair_state = st;
        taskEXIT_CRITICAL(&s_lock);

        set_scene(SCENE_PAIR);
        set_text_ex("配对相框", app_pair_text((app_pair_view_state_t)st, (app_pair_view_result_t)rs), true);
        break;
    }

    case EV_PAIR_BOUND:
        taskENTER_CRITICAL(&s_lock);
        s_snapshot.entry_len = 0;
        taskEXIT_CRITICAL(&s_lock);
        set_scene(SCENE_IDLE);
        set_text("配对成功", "正在准备相框");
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
    taskEXIT_CRITICAL(&s_lock);
    return APP_OK;
}
