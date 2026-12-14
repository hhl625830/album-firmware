/**
 * app_event.h — 事件总线契约（开发文档 §2.2）
 *
 * 全工程唯一跨域通信通道：
 *   - 队列深度 32，事件体 ≤32 字节；
 *   - 队列满时丢事件并计数（app_event_dropped_count），绝不阻塞生产者（音频路径尤其）；
 *   - 大数据（照片、ASR 文本）只传引用计数句柄，不传裸指针、不传栈地址；
 *   - 事件 ID 顺序即 ABI，只允许在 EV_AUDIO_OVERFLOW 之后、EV_ID_MAX 之前追加。
 *
 * 订阅回调运行在 app_core 的分发任务里，禁止在回调内做阻塞 IO / 网络 / 大块分配。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "app_ref.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * V1.9 T35：Wi-Fi 扫描结果的**唯一事件 schema**。
 *
 * 放在 app_event.h 而不是 app_net.h：写者 app_net、读者 app_ui_model 分别属于
 * 网络域与渲染域，两者不得互相依赖；共享的只能是 app_core 的事件契约。
 * 结构里**没有 BSSID 字段**，只有 ssid / rssi / auth —— 隐私红线的编译期体现。
 * 12×40B + count = 481B，走 app_ref 句柄（8KB 槽）而不是值事件。
 * ---------------------------------------------------------------------- */
#define APP_WIFI_SCAN_MAX 12U

typedef struct {
    char    ssid[33];    /* 可见 SSID，NUL 结尾 */
    int8_t  rssi;        /* dBm，越大越强 */
    uint8_t auth;        /* wifi_auth_mode_t */
    uint8_t reserved[5]; /* 对齐/扩展；禁止塞 BSSID/MAC */
} app_wifi_ap_t;

_Static_assert(sizeof(app_wifi_ap_t) == 40, "app_wifi_ap_t 必须固定 40B（12 条=480B）");

typedef struct {
    uint8_t      count;                    /* 0..APP_WIFI_SCAN_MAX */
    app_wifi_ap_t ap[APP_WIFI_SCAN_MAX];   /* 按 RSSI 降序 */
} app_wifi_scan_payload_t;

typedef enum {
    EV_NET_UP = 0,
    EV_NET_DOWN,
    EV_NET_PROV_NEEDED,
    EV_VOICE_WAKE,
    EV_VOICE_LISTENING,
    EV_VOICE_ASR_TEXT,
    EV_VOICE_MUTED,
    EV_SEARCH_START,
    EV_SEARCH_RESULT,
    EV_SEARCH_NOT_FOUND,
    EV_SEARCH_DEGRADED,
    EV_PHOTO_READY,
    EV_PHOTO_FAIL,
    EV_CACHE_EVICT,
    EV_CACHE_LOW_SPACE,
    /* 命令主链路（轮询 → 执行 → ack）在 app_photo 域内闭环；仅异步渲染回执跨域。
     * EV_PHOTO_READY / EV_PHOTO_FAIL 是业务结果；EV_PHOTO_RENDER_RESULT 用于确认画面。
     * 这一条是给加速器用的
     * 「有命令，立刻拉一次」提示 —— MQTT 只做加速，丢了也不影响正确性。 */
    EV_CMD_NUDGE,
    EV_OTA_AVAILABLE,
    EV_OTA_PROGRESS,
    EV_OTA_FAILED,
    EV_AUDIO_OVERFLOW,
    EV_SD_FAULT,
    /* 配对：进度事件一条带全（状态/位数/上次结果/已输入字符），避免多条事件乱序拼出错误界面。
     * p.raw[0]=pair_state_t p.raw[1]=已输入位数 p.raw[2]=pair_result_t
     * p.raw[3..3+len) = 已输入的 ASCII 数字（0~6 字节，未输入的位不占长度）
     *
     * 为什么把码字符也塞进来：屏幕画的是 6 个格子，只给「位数」时只能涂实心块，
     * 用户看不到自己输的数字，输错也没法核对 —— 配对失败率最高就来自这里。
     * 渲染层不许反查 pair_flow（分层红线），所以只能随事件带过来。 */
    EV_PAIR_PROGRESS,
    EV_PAIR_BOUND,     /* 已拿到凭据：其他域（如命令轮询）据此开始工作 */
    /* 用户在候选条上点了第 N 张：p.raw[0] = **总下标**（不是页内下标）。
     * 事件只表达「想看这张」，取图与上屏仍归 app_photo —— 下标要由收到事件的域
     * 用 app_cand 解析成 asset_id，因为候选表可能已被新一轮检索替换。 */
    EV_UI_SELECT,
    /* 屏上即将换图但还没画出来：ui_model 据此画占位，而不是留着上一张。
     * 没有它，用户点完候选要盯着旧图等 1~3 秒下载，这与「点了没反应」无法区分。 */
    EV_PHOTO_LOADING,
    /* 配对键盘的一次按键：p.raw[0] = 键值（0~9 / KP_KEY_DEL）。
     * 只送「按了什么」，不理解「现在能不能按」—— 闸门在 pair_flow 里，
     * 否则触摸层要复制一套状态判断，两边迟早不一致。 */
    EV_PAIR_KEY,
    /* 上一次升级未完成，bootloader 已把设备退回旧版本。
     * 由「当前运行的镜像状态 == ABORTED/INVALID」推出，而不是靠新镜像自己上报 ——
     * 那个镜像已经跑不起来了，没机会说话。 */
    EV_OTA_ROLLED_BACK,
    /* ================= v1.1 语音链路：只追加，既有值不变（ABI 安全） ================= */
    /* 请求切换静音。发者：app_touch（点角标）/ app_console（mic on|off）。
     * 收者：**只有 app_voice**（静音的唯一写者），且它只在事件回调里置标志 +
     * app_task_notify()，真正的 audio_mic_enable() 在自己任务里做（回调有 5ms 期限）。
     * 丢了会怎样：用户点了角标没反应 —— 只能再点一次，不会产生错误状态。 */
    EV_VOICE_MUTE_TOGGLE,
    /* VAD 起音（已进入 RECORDING）。发者：app_voice。收者：app_ui_model。
     * 与 EV_VOICE_WAKE 分开是因为副行文案不同（「我在听」vs「说完等一下」）。
     * 丢了会怎样：屏上停在「我在听」，录音本身继续，出图不受影响。 */
    EV_VOICE_RECORDING,
    /* 本轮结束（触摸取消 / 误唤醒超时 / 失败态驻留结束）。发者：app_voice。
     * 收者：app_ui_model —— 它据此回「本轮开始前那张照片」（cur_asset_id 非空时
     * 切 SCENE_PHOTO，为空才回 SCENE_IDLE）。丢了会怎样：屏上停在错误/思考态，
     * 直到下一次唤醒才恢复，所以这条是「不许丢」的那一类，但仍是值事件（无载荷）。 */
    EV_VOICE_IDLE,
    /* 没听清（ASR 空文本 / 超时 / 上游 5xx）—— PRD 文案 #6。
     * 发者：app_voice（voice_uplink 分类后）。收者：app_ui_model。
     * 丢了会怎样：用户看不到「请再说一次」，只能自己猜 → 与 ERR_NET 合并成同一条
     * 用户体验上的失败，可接受但不理想。 */
    EV_VOICE_ERR_ASR,
    /* 网络不太好（上传/检索超时、5xx、429、401）—— PRD 文案 #7。
     * 发者：app_voice。收者：app_ui_model。丢了会怎样：同 EV_VOICE_ERR_ASR。 */
    EV_VOICE_ERR_NET,
    /* 没有联网（唤醒命中的第一时间判出 net_is_online() 为假）—— PRD 文案 #8。
     * 发者：app_voice（此时**不录音、不上传**）。收者：app_ui_model。
     * 丢了会怎样：用户对着没网的设备说完整句，白等一轮才失败。 */
    EV_VOICE_OFFLINE,
    /* ================= v1.2 设备端解绑（长按 → 确认） ================= */
    /* 按住进度。p.raw[0] = 1：已按满 HINT_MS，屏上显示「继续按住解除绑定」；
     * 0：松手/移开，收起提示。发者：app_touch。收者：app_ui_model。
     * 丢了会怎样：用户松手后提示挂在屏上不消失 —— 所以松手那条是「必须发」的，
     * 而它在触摸回调里，发送失败也只能下次触摸再纠正（不重试，避免阻塞回调）。 */
    EV_UI_UNBIND_HOLD,
    /* 已按满 FIRE_MS：请求弹出确认框。发者：app_touch。收者：app_ui_model。
     * 只是「请求」—— 真正不可撤销的动作要等用户在弹窗上确认（EV_UI_UNBIND_CHOICE） */
    EV_UI_UNBIND_ASK,
    /* 弹窗选择：p.raw[0] = 0 取消 / 1 确认解除。
     * 发者：app_touch。收者：ui_model（切回/切到「正在解除」）+ app_net（执行）。
     * 两个订阅者是刻意的：屏幕反馈与网络副作用属于不同域，让 ui_model 去调网络
     * 会把「事件 → 语义」变成「事件 → 动作」。 */
    EV_UI_UNBIND_CHOICE,
    /* 整串 6 位配对码（BLE 配网通道写入）。p.raw = 6 个 ASCII 数字 + '\0'，len=7。
     * 发者：app_ble。收者：app_pair（走 pair_flow_set_code，与触屏键盘同一个状态机）。
     * 为什么不拆成 6 条 EV_PAIR_KEY：按键通道是单槽的，连发必丢位 ——
     * 用户会看到"手机上显示已发送，相框上只有 2 个格子亮着"。 */
    EV_PAIR_CODE,
    /* 开发期预览：把屏幕切到指定场景，**不产生任何业务副作用**。
     * p.raw[0] = app_scene_id_t。发者：app_console（自检命令）。收者：只有 app_ui_model。
     *
     * 为什么要一条独立事件而不是复用 EV_PHOTO_READY / EV_PAIR_BOUND：
     * 那两条的订阅者除了 ui_model 还有 app_photo（kick 轮询）、app_voice（状态机）、
     * main（配对后延迟重启）。用它们「退回照片页」会顺带踢一次命令轮询、动一次语音
     * 状态机 —— 一个「只是想看看排版」的动作不该有这些后果。
     *
     * 丢了会怎样：预览命令没反应，按第二次即可。 */
    EV_UI_DEBUG_SCENE,
    /* ================= v1.3 T04：只追加，既有值不变（ABI 安全） =================
     * 值事件（≤20B），一律不进 app_event_post_ref() 的句柄通道。
     * EV_NEW_PHOTO_HINT : show_assets 上屏成功（无载荷）；只触发非阻断角标，不切场景。
     * EV_DISPLAY_CONFIG : display_config 解析成功（无载荷）；消费方回读 app_core RAM 快照。
     * EV_NET_CLAIM_CODE : SoftAP /provision 收到 claim_code（raw[0..5]=6 位 ASCII）；
     *                     app_pair 注入既有 pair_flow → net_claim，失败保留已填 Wi-Fi。
     * EV_UI_SHOW_QR     : SET 短按（无载荷）；ui_model 回读 app_state.qr_payload 决定
     *                     是否进 SCENE_BIND_QR，SN 取不到就不显示、不编造。
     * EV_KEY_ACTION     : 4 键手势统一出口（raw[0]=app_key_id_t，raw[1]=app_key_gesture_t）。
     *                     VOL± 由 app_audio 调 audio_set_volume；MODE 长按由 app_net
     *                     走重配网。单独一条而不是塞进 EV_PAIR_KEY：后者只表达数字位，
     *                     音量/重配网与配对码是三件互不重叠的事。 */
    EV_NEW_PHOTO_HINT,
    EV_DISPLAY_CONFIG,
    EV_NET_CLAIM_CODE,
    EV_UI_SHOW_QR,
    EV_KEY_ACTION,
    /* ================= v1.4 只追加：主界面左右滑动浏览已缓存照片 =================
     * p.raw[0] = 方向：0 = 上一张（更新的一张），1 = 下一张（更旧的一张）。
     *
     * 为什么需要一条新事件：此前主界面（SCENE_PHOTO）在**观看态**下对任何手势都不响应
     * （`touch_policy_swipe` 观看态一律 NONE —— 那是刻意的，防止擦屏把照片擦没了）。
     * 于是缓存里那几百张照片在设备上根本没有入口：用户左右滑，固件收到手势却什么都不做。
     *
     * 发者：app_touch（观看态水平滑动，≥BROWSE_SWIPE_MIN_PX 且不明显偏竖直）。
     * 收者：**只有 app_photo** —— 它才是缓存的读者与 current_asset 的唯一写者。
     * 触摸层只知道「用户想往哪个方向翻」，不知道索引里有几张、当前在第几张：
     * 那两件事要读缓存索引，而索引的主人不是 touch。
     *
     * 丢了会怎样：这一下滑动没反应，用户再滑一次即可，不会产生错误状态。
     * 与 EV_UI_SELECT 的区别：那条带的是**候选表**里的总下标（检索结果，可能未缓存），
     * 这条只是方向（缓存里已存在的照片，必定能直接上屏）。 */
    EV_PHOTO_BROWSE,
    /* 展示结果回执：p.raw[0..3]=app_state.cur_asset_revision，p.raw[4]=1 成功 / 0 失败。
     * 只在渲染层解码并应用到 LVGL 后发送；app_photo 用 revision 关联在途命令。 */
    EV_PHOTO_RENDER_RESULT,
    /* SCENE_FAULT 的最短可见时长到期。发者：app_ui_model 的一次性定时器回调；
     * 收者：只有 app_ui_model。p.u32 = 故障代际 token，旧代的迟到事件必须丢弃 ——
     * 否则一次新失败刚上屏就会被上一代定时器「恢复」掉。
     * 走事件总线而不是在定时器回调里切场景：场景的唯一写者仍是 ui_model。 */
    EV_UI_FAULT_RECOVER,
    /* ================= V1.9 T34：灰 Wi-Fi 角标的两个入口（只追加） =================
     * EV_UI_WIFI_OPEN：已绑定设备点灰标；无载荷。
     *   发者 app_touch；收者 app_wifisetup（T35，入口再校验 paired）。
     *   丢了：点一下没反应，再点一次。
     * EV_UI_PROV_HINT：未绑定设备点灰标；无载荷。
     *   发者 app_touch；收者 app_ui_model —— 回原配网引导（二维码或热点提示），
     *   **绝不触发扫描**。丢了：用户点了没反应，必须靠再点恢复。 */
    EV_UI_WIFI_OPEN,
    EV_UI_PROV_HINT,
    /* ================= V1.9 T35：扫描结果与覆盖页退出（只追加） =================
     * EV_WIFI_SCAN_RESULT：p.ptr = app_ref_t*（app_wifi_scan_payload_t）。
     *   发者 app_wifisetup；收者 app_ui_model（复制到自身 PSRAM 表后总线自动 release）。
     * EV_WIFI_SCAN_FAILED：p.raw[0] = 0（无 AP）/ 1（驱动错误）。
     * EV_WIFI_CLOSE：无载荷；app_wifisetup + app_ui_model，退出覆盖页回照片。 */
    EV_WIFI_SCAN_RESULT,
    EV_WIFI_SCAN_FAILED,
    /* V1.9 T36/T37：列表选中、密码键盘、连接结果。 */
    EV_WIFI_SELECT,
    EV_WIFI_KEY,
    EV_WIFI_CONNECT_RESULT,
    EV_WIFI_CLOSE,
    EV_ID_MAX
} app_event_id_t;

/**
 * EV_PHOTO_BROWSE 的方向常量。**唯一定义在这里**：判据在 touch_policy，
 * 消费在 app_photo，两处各写一个 0/1 字面量的话，某天改了一处就会变成
 * 「左滑看更新的那张」—— 而它看起来完全正常，只是方向反了。
 */
#define APP_BROWSE_DIR_PREV 0U /* 上一张：更新的一张 */
#define APP_BROWSE_DIR_NEXT 1U /* 下一张：更旧的一张 */

#define APP_EVENT_PAYLOAD_BYTES 20

typedef struct {
    app_event_id_t id;
    uint16_t       len;   /* p.raw 有效字节数 */
    uint16_t       seq;   /* 生产者序号，丢事件时用于定位 */
    uint32_t       ts_ms; /* esp_timer 毫秒时基，由 post 覆写 */
    union {
        uint32_t u32;
        int32_t  i32;
        void    *ptr;     /* 仅限引用计数句柄 */
        uint8_t  raw[APP_EVENT_PAYLOAD_BYTES];
    } p;
} app_event_t;

/*
 * 设备侧（32 位指针）必须 ≤32 字节：id4 + len2 + seq2 + ts4 + payload20 = 32，卡满。
 * ⚠️ 64 位宿主上 union 含 `void *ptr` → 对齐升到 8，整个结构体变成 40 字节。
 * 这是平台差异不是设计超标，所以断言只在设备侧生效 —— 否则引用 app_event.h 的
 * host 单测（如 t_disp_policy）会在编译期直接失败，而设备固件其实是对的。
 */
_Static_assert(sizeof(void *) > 4 || sizeof(app_event_t) <= 32,
               "事件体必须 ≤32 字节（§2.2，仅设备侧约束）");

typedef void (*app_event_handler_t)(const app_event_t *ev, void *ctx);

/* 内部：由 app_core_init() / app_core_start() 调用，业务组件不得直接调 */
app_err_t app_event_platform_init(void);
app_err_t app_event_platform_start(void);

app_err_t app_event_post(const app_event_t *ev);
app_err_t app_event_subscribe(app_event_id_t id, app_event_handler_t fn, void *ctx);

/** 退订指定回调（按 id + fn 匹配）。一次性任务在自删除前必须调用，
 *  否则迟到的事件仍会进入已消亡任务使用的回调。找不到返回 APP_ERR_NOT_FOUND。 */
app_err_t app_event_unsubscribe(app_event_id_t id, app_event_handler_t fn);

/* ---------------------------------------------------------------------------
 * 数据面：句柄事件（技术方案 §4.2.4 通道二）
 *
 * 只允许 EV_VOICE_ASR_TEXT / EV_SEARCH_RESULT 走这条路：这两条丢了用户看得见
 * （「说了话，相框永远在想」），所以用独立 8 深队列，队列满时返回 BUSY 让生产者
 * 明确失败，而不是像控制面那样静默丢弃。
 *
 * 所有权：post 成功后句柄归总线，分发完由总线 release()，调用方不得再用；
 * 订阅者要跨回调持有必须自行 app_ref_acquire()。post 失败时调用方负责 release。
 * ------------------------------------------------------------------------- */
#define APP_EVENT_REF_QUEUE_LEN 8

app_err_t app_event_post_ref(app_event_id_t id, app_ref_t *h);
uint32_t  app_event_ref_dropped_count(void);

/* 主动拉取模式（适合自带任务循环的组件）；与订阅二选一 */
app_err_t app_event_wait(app_event_t *out, uint32_t timeout_ms);

uint32_t app_event_dropped_count(void);
uint32_t app_event_queue_depth(void);

/** 慢订阅者观测（回调 >1ms）：calls=累计次数 max_us=历史最慢单次 max_id=那次事件 id。
 *  只读统计，不影响分发语义；供 60s 遥测定位「谁在拖住 prio15 事件总线」。 */
void app_event_slow_stats(uint32_t *calls, uint32_t *max_us, uint32_t *max_id);

/** 控制面丢弃按类计数，out[7] 顺序：voice/photo/net/pair/wifi/ui/other。
 *  总数仍由 app_event_dropped_count() 给出；此接口只回答「丢的是哪一类」。 */
void app_event_dropped_by_cat(uint32_t out[7]);

/* ---------------------------------------------------------------------------
 * v1.3 键位语义（T01 只追加契约，不含实现；实现归 T04 的 app_key.c）
 *
 * 四个 ADC 键已在 BSP 上存在，枚举值是稳定 ABI，T04 不得重排。
 * app_key 层把电压采样归一成「键 + 手势」，再 post 既有值事件；
 * T01 只追加了 app_key_id_t 契约、未动事件 ID；T04 在 EV_ID_MAX 之前按 ABI
 * 纪律追加了 5 条值事件（见本枚举末尾），既有值全部不变。
 *
 * 手势 → 既有事件语义（消费方各自订阅，app_key 只表达「按了什么」）：
 *   VOL_UP / VOL_DOWN 单击：EV_PAIR_KEY 的数字位导航 / 候选翻页（由当前场景解释）
 *   MODE   单击：EV_UI_SELECT（候选条选择）；双击：场景切换请求（T04 定义）
 *   SET    单击：EV_VOICE_MUTE_TOGGLE；双击：EV_PAIR_CODE 入口；
 *          长按：EV_UI_UNBIND_HOLD → EV_UI_UNBIND_ASK → EV_UI_UNBIND_CHOICE
 *          取消（松手 / 移开）必须发 EV_UI_UNBIND_HOLD(0)，且**不清除任何数据**。
 * 长按进度只送事件、不做阻塞 IO；二次确认前不执行任何不可撤销动作。
 * ------------------------------------------------------------------------- */
typedef enum {
    APP_KEY_VOL_UP = 0,
    APP_KEY_VOL_DOWN,
    APP_KEY_MODE,
    APP_KEY_SET,
    APP_KEY_ID_MAX
} app_key_id_t;

#ifdef __cplusplus
}
#endif
