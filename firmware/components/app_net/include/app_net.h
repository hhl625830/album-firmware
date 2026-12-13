/**
 * app_net.h — 联网与云端接入（开发文档 §4.1 / 技术方案 §4.5）
 *
 * 约定：
 *   - 设备鉴权走 `Authorization: Device <device_jwt>`，令牌 24h；
 *   - 令牌靠长期凭据（配对时下发，存 NVS）续期，**不依赖会话**；
 *   - 写接口必带 Idempotency-Key；
 *   - household_id 一律服务端派生，设备侧不知情也不传。
 *
 * 分层：本模块只负责"把请求发出去、把字节收回来、把令牌管好"，
 * 不解析业务字段（那是 app_mqtt 的事），也不决定业务重试次数（调用方给上限）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "app_search.h"
#include "pair_flow.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_NET_DEFAULT_TIMEOUT_MS 8000U
#define APP_NET_TICKET_URL_MAX     512U
#define APP_NET_TICKET_TTL_MAX_S   900U  /* §4.2：下载凭证 ≤15min */
#define APP_NET_RESP_MAX           (64U * 1024U) /* 20 条命令带 asset_ids 也在 8KB 内，64KB 是安全余量 */
#define APP_NET_TOKEN_MAX          640U  /* JWT 实测 ~250B，留余量给 future claims */
#define APP_NET_ID_MAX             40U   /* uuid 36 + NUL */
#define APP_NET_SECRET_MAX         80U

/* 令牌提前量：剩不到 6h 就换，避免"刚发出去就过期" */
#define APP_NET_TOKEN_REFRESH_AHEAD_S (6 * 3600)

typedef struct {
    const char    *method;       /* "GET" / "POST"，NULL 视为 GET */
    const char    *url;
    const char    *auth_scheme;  /* "Device"（设备接口）/ NULL（匿名接口，如 claim / token） */
    const char    *idem_key;     /* 写接口必带 */
    const char    *content_type;
    /**
     * Range 头原文（如 `bytes=65536-131071`），NULL 表示整份取。
     * 只有 OTA 分片下载用它：图片走预签名 URL，不经过这里。
     * 单独开一个字段而不是让调用方拼 header，是为了让「Range 被忽略」这件事
     * 有一个明确的地方可以被检测（看 status 是 206 还是 200）。
     */
    const char    *range;
    const uint8_t *body;
    size_t         body_len;
    /**
     * 额外的一个自定义头（目前只有语音上行的 `X-Audio-Ms` 用它）。
     *
     * 为什么是「一对 name/value」而不是「头数组」：本工程只有一个非标准头，
     * 做成数组就要额外定义「谁拥有这块内存、活多久、谁来释放」，而收益是零。
     * 真要出现第二个，再加一个字段也比凭空设计一套生命周期规则便宜。
     * `header_name == NULL` 表示不带这个头。
     */
    const char    *header_name;
    const char    *header_value;
    uint32_t       timeout_ms;   /* 0 用默认值 */
} app_http_req_t;

typedef struct {
    int      status; /* HTTP 状态码；-1 表示未拿到响应 */
    uint8_t *buf;    /* MALLOC_CAP_SPIRAM 分配，用 http_resp_free() 释放 */
    size_t   len;
} app_http_resp_t;

app_err_t net_init(void);
app_err_t net_provision_start(void);
bool      net_is_online(void);

/**
 * NVS 里是否已有 Wi-Fi 凭据（缓存值，不读 flash）。
 *
 * 与 net_is_online() 的区别是**用户要做的动作不一样**：没有凭据 → 让用户去配网；
 * 有凭据但没拿到 IP → 用户只能等（或去检查路由器）。配对流程靠前者决定
 * 「现在到底该不该让人输 6 位码」—— 没有 Wi-Fi 的相框提交必然失败，
 * 先把键盘摆出来只会让用户白敲一遍再收到「网络不通」。
 */
bool      net_has_wifi(void);

/** 系统时间是否可信（SNTP 已同步）。时间不可信时令牌有效期只能靠 401 兜底 */
bool net_time_valid(void);

/**
 * 写入设备长期凭据（配对成功后由上层调用，内部立即落 NVS）。
 * 只需调用一次；重启后由 net_init() 自动读回。
 */
app_err_t net_set_credentials(const char *device_id, const char *device_secret);

const char *net_device_id(void);

/**
 * 本机序列号：由出厂 Wi-Fi MAC 派生（"SN-" + 12 位十六进制）。
 *
 * 为什么必须是稳定值：服务端用 SN 判断「还是不是这台设备」——
 * 换绑、幂等重放、解绑后重新配对全靠它。SN 一旦漂移，同一台相框会变成
 * 一排孤儿设备，而用户在小程序里看到的是「一个家里有 5 台相框」。
 * 取不到 MAC 时返回空串，调用方必须放弃配对而不是编一个随机 SN。
 */
const char *net_sn(void);

/** 是否已有可用凭据（配对完成且凭据已落 NVS） */
bool net_is_paired(void);

/**
 * 设备配对：匿名 POST /v1/devices/claim，成功后凭据立即写 NVS。
 *
 * 本函数**不重试**：重试节奏与"要不要重试"由 pair_flow 决定（网络失败保留输入再试，
 * 服务端拒绝就清空输入）。服务端对「同码 + 同 SN」做了幂等重放，所以原样重发是安全的。
 *
 * *out_result 给出可归类的原因，供 pair_flow_on_result() 直接消费；
 * 返回值只是错误码，业务判断一律看 *out_result。
 */
app_err_t net_claim(const char *code, const char *name, pair_result_t *out_result);

/**
 * 起配对任务（`APP_TASK_PAIR`）。已配对时**直接返回成功且不起任务** ——
 * 设备一辈子只配对一两次，没必要常驻一个空转循环。
 *
 * 由 net_init() 调用；配对成功后任务自行退出。
 */
app_err_t net_pair_start(void);

/** 服务基址（NVS 可覆盖，缺省取编译期宏 APP_NET_BASE_URL_DEFAULT） */
const char *net_base_url(void);
app_err_t   net_set_base_url(const char *url);

/**
 * 写 Wi-Fi 凭据到 NVS（**重启后生效**）。
 *
 * 为什么不热切换：改 SSID 意味着断开当前 AP、重建 STA 配置、丢弃已连的 socket，
 * 而此刻可能正有一条命令在下载。配网是一次性动作，重启比热切换少一整类竞争条件。
 * ssid 1~32 字节；psk 为空表示开放网络，否则必须 8~63 字节。
 */
app_err_t net_set_wifi(const char *ssid, const char *psk);

/**
 * BLE 配网提交：写凭据并切网（立即返回，切换在 net 任务里做）。
 *
 * 与 net_set_wifi 的区别：后者只落 NVS、等下次开机才生效；本函数走的是
 * AP 配网那条**已经跑通**的切换路径（停 httpd → 退回纯 STA → set_config → connect），
 * 所以手机写完密码后几秒内就能看到「已联网」。
 *
 * 校验口径与 prov_parse 一致：SSID 1~32 字节；PSK 为空表示开放网络，
 * 非空则必须 8~63 字节（WPA2-PSK 的合法长度）。
 */
app_err_t net_apply_wifi(const char *ssid, const char *psk);

/* -------------------------------------------------------------------------
 * V1.9 T35：设备端 Wi-Fi 扫描（异步受理）
 *
 * 与 net_apply_wifi() 同一风格：本函数只回答「扫描请求受理了没有」，
 * 不返回扫描结果。结果由 `WIFI_EVENT_SCAN_DONE` 落到本模块的固定缓存，
 * 调用方轮询 `net_wifi_scan_state()`，收敛后再 `net_wifi_scan_copy()` 取走。
 *
 * 隐私（Q8）：缓存结构**没有 BSSID 字段**，只保留 ssid / rssi / auth；
 * `wifi_ap_record_t` 不出本文件；任何 APP_LOG* 不打印 SSID/BSSID/口令。
 * 扫描结果不进入任何上行请求。
 * ---------------------------------------------------------------------- */
#define NET_WIFI_SCAN_MAX 12U

/**
 * 一条扫描结果。固定 40 字节（33 + 1 + 1 + 5 保留），
 * 12 条 = 480B，整块常驻 PSRAM，不随每次扫描增长。
 */
typedef struct {
    char    ssid[33];   /* 可见 SSID，已保证 NUL 结尾 */
    int8_t  rssi;       /* dBm，越大越强 */
    uint8_t auth;       /* wifi_auth_mode_t，仅用于 UI 是否需要密码 */
    uint8_t reserved[5];/* 对齐/后续扩展位；**禁止**塞 BSSID/MAC */
} net_wifi_ap_t;

_Static_assert(sizeof(net_wifi_ap_t) == 40, "net_wifi_ap_t 必须固定 40B（12 条=480B）");

typedef enum {
    NET_WIFI_SCAN_IDLE = 0, /* 从未扫描 / 已被读取后的静止态 */
    NET_WIFI_SCAN_RUNNING,  /* 已受理，等待 WIFI_EVENT_SCAN_DONE */
    NET_WIFI_SCAN_DONE,     /* 完成，缓存可读（count 可能为 0） */
    NET_WIFI_SCAN_FAILED    /* 驱动拒绝或取结果失败 */
} net_wifi_scan_state_t;

/**
 * 发起一次异步扫描。
 *
 * 返回 APP_OK 表示**受理**；APP_ERR_BUSY 表示已有一轮在途；
 * APP_ERR_INVALID_STATE 表示当前处于 SoftAP 配网（扫描会扰动 AP）；
 * APP_ERR_WIFI 表示驱动拒绝（未 start / 未配网等）。
 */
app_err_t net_wifi_scan_start(void);

net_wifi_scan_state_t net_wifi_scan_state(void);

/** 当前缓存条数（0..NET_WIFI_SCAN_MAX；按 RSSI 降序） */
uint8_t net_wifi_scan_count(void);

/**
 * 把缓存逐条拷进调用方数组（最多 cap 条），返回实际拷贝条数。
 * 缓存只存 ssid/rssi/auth，不含 BSSID；调用方拿到的就是 UI 可用的全部信息。
 */
uint8_t net_wifi_scan_copy(net_wifi_ap_t *out, uint8_t cap);

/**
 * 只清 Wi-Fi 凭据（SSID/密码），**保留**配对凭据与 base_url。
 * 用于让设备重启后进入 SoftAP 配网模式重新选网 —— 与 net_clear_credentials（解绑）
 * 是两件事：换网不该丢掉家庭绑定。重启后生效。
 */
app_err_t net_clear_wifi(void);

/**
 * 解绑：清掉 device_id / device_secret / token（NVS 一并落盘）。
 * Wi-Fi 与 base_url 保留 —— 解绑是「换一个家庭」，不是「换一个网络」。
 * 调用后设备回到未配对状态，需要重启才能重新进配对页。
 */
app_err_t net_clear_credentials(void);

/**
 * 设备端自助解绑：让服务端把这条绑定标记为已解除（设备令牌鉴权，幂等）。
 *
 * 与 net_clear_credentials 的分工：**本函数只通知服务端，不动本地任何状态**。
 *   - 先通知再清本地：反过来做就没有令牌了，服务端那台设备会永远留在家里的
 *     「我的相框」列表里（幽灵设备），而原主人点它下发命令永远没人执行；
 *   - 失败也允许继续：设备是用户买回家的实物，服务端连不上不能成为解不了绑的理由。
 *
 * 调用方（app_photo 的解绑流程）负责清理顺序：通知 → 清缓存 → 弃凭据 → 重启。
 */
app_err_t net_self_unbind(void);

/** 一次性状态快照，给控制台/遥测用（不在别处做多字段拼装） */
typedef struct {
    bool   online;      /* STA 已拿到 IP */
    bool   paired;      /* 有 device_id + device_secret */
    bool   time_valid;  /* SNTP 已同步 */
    bool   has_wifi;    /* NVS 里有 SSID */
    bool   prov_active; /* SoftAP 配网服务正在运行 */
    char   ap_ssid[32]; /* 配网热点名（prov_active 时有效） */
    int8_t rssi;        /* 未连接时为 0 */
    char   ip[16];
    char   sn[24];
    char   device_id[APP_NET_ID_MAX];
    char   base_url[160];
} net_status_t;

app_err_t net_status(net_status_t *out);

/**
 * 确保手上有一个"还够用"的设备令牌：有效则直接返回，
 * 剩余 < 6h 或从未取到则用长期凭据换一个新的。无凭据返回 APP_ERR_AUTH。
 */
app_err_t net_ensure_token(void);

/**
 * 把当前设备令牌拷一份到调用方缓冲（**锁内** memcpy，不触发任何 HTTP）。
 *
 * 与 net_ensure_token() 的分工：M2 的 MQTT 客户端需要在自己的任务里把令牌作为
 * CONNECT password 交给 esp-mqtt（它会在内部长期持有这份字符串）。若在这里隐式
 * 调用 net_ensure_token()，就会让「取一份密码快照」变成一次可能阻塞数秒的 HTTP
 * 往返，且会把续期逻辑藏进一个看似无害的 getter —— 因此对调用方的约定是：
 *   **先显式 net_ensure_token() 确认有票，再 net_token_copy() 取快照。**
 *
 * 空 token 返回 APP_ERR_AUTH（调用方据此跳过本轮连接、按退避重试）；
 * 缓冲不足返回 APP_ERR_NO_MEM；拿不到 s_cred 锁返回 APP_ERR_BUSY。
 */
app_err_t net_token_copy(char *out, size_t cap);

/** 强制丢弃当前令牌（401 后调用），下次请求会自动换新 */
void net_invalidate_token(void);

/** 单次请求，不重试、不换令牌。失败时 resp->status 可能为 -1 */
app_err_t http_request(const app_http_req_t *req, app_http_resp_t *resp);

/**
 * 带策略的请求：按 net_retry.h 的判据决定重试/换令牌/放弃。
 * max_attempts 含首次尝试（建议 3）。在调用方任务上下文里阻塞等待退避。
 */
app_err_t net_request_retry(const app_http_req_t *req, app_http_resp_t *resp, uint8_t max_attempts);

void http_resp_free(app_http_resp_t *resp);

/** 换 L2/L1 的短时效 GET 凭证 */
app_err_t net_ticket_get(const char *asset_id, const char *layer,
                         char *out_url, size_t cap, uint32_t *ttl_s);

/**
 * 设备侧检索：`POST /v1/devices/dialog/query` → 候选 asset_id 列表。
 *
 * 为什么不是 `/v1/dialog/query`：那条是会话令牌（小程序）。设备只有 Device 令牌，
 * 换一种令牌去调同一入口等于把两种鉴权混成一个守卫。
 *
 * 解析结果**不自己校验**，而是拼成 app_search.h 定义的定长载荷交给
 * `app_search_parse()`：能上总线的字节与能从网络来的字节走同一个校验器，
 * 否则「云端的错数据」和「别人塞进事件队列的错数据」会有两套判据。
 *
 * - 列表为空 / status != matched → APP_ERR_NOT_FOUND（由调用方发 NOT_FOUND）
 * - 载荷非法（id 不合法、重复、超上限）→ APP_ERR_PARSE
 */
app_err_t net_search(const char *text, uint8_t top_k, const char *modality,
                     app_search_result_t *out);

/* ---------------------------------------------------------------- 语音上行 */

/**
 * 单轮上行的**总**预算（从「录音结束」到「拿到响应」，含 1 次重试）。
 *
 * 与 `app_voice.h` 的 `APP_VOICE_UPLINK_DEADLINE_MS` 必须同值 —— app_voice 里有一句
 * `_Static_assert` 钉着。为什么这个数在 app_net 里也有一份：本模块**不允许**依赖
 * app_voice（分层表里 app_net 只依赖 app_core），而 6500 是传输层的属性
 * （两次 socket 超时的上界），不是状态机的阈值。
 */
#define APP_NET_VOICE_DEADLINE_MS 6500U

/** 单次 socket 读写超时的兜底值（调用方显式传入时以传入值为准） */
#define APP_NET_VOICE_SOCKET_MS 2500U

/** WAV 上传硬上限（设计 §2.10a：≤ 327680B）。超了本地就拒，不发 —— 发出去必然 413 */
#define APP_NET_VOICE_WAV_MAX (320U * 1024U)

/**
 * 设备侧语音上行：`POST /v1/devices/voice/query`。
 *
 * **只做传输，不解析业务字段**：响应字节交 `voice_query_parse()`（纯逻辑，host 可测）。
 * 理由与 net_search 同：能被 host 断言的解析不该藏在需要 socket 的函数里；
 * 而且这里一旦自己判 `asr.status`，"12 行映射表"就分成了两处。
 *
 * 参数：
 *   - `wav` / `wav_len`：**整包** WAV（44B 头 + PCM），由 `voice_rec_finish()` 就地打好。
 *     指针只在调用期间被使用，函数返回后调用方可覆写缓冲（复用是安全的）。
 *   - `audio_ms`：设备侧时长，进 `X-Audio-Ms` 头。传 **WAV 实际时长**而不是"有效语音时长"：
 *     后端会把它与 data 块算出的时长对账，偏差 >2000ms 会打 warn。传 speech 时长
 *     （扣掉首尾静音后）在正常路径上就会偏 1s+，等于给每条日志都加一条假告警。
 *   - `idem_key`：幂等键，**两次尝试复用同一个**。不复用就退化成两次独立 ASR
 *     （白付一次钱），而且服务端的 409 去重完全失效。
 *   - `timeout_ms`：**单次** socket 读写超时（0 用 APP_NET_DEFAULT_TIMEOUT_MS）。
 *     整轮上限由 APP_NET_VOICE_DEADLINE_MS 兜底，见下面的两次尝试判据。
 *
 * 返回值：
 *   - 拿到 HTTP 响应即 `APP_OK`（4xx/5xx 由调用方按 `resp->status` 分类，
 *     映射表在 `voice_query_classify_status()`）
 *   - 传输失败：`APP_ERR_OFFLINE` / `APP_ERR_TIMEOUT` / `APP_ERR_HTTP`
 *   - 参数非法：`APP_ERR_INVALID_ARG`（wav_len 越界、幂等键空等）
 *
 * 两次尝试的判据（设计 §2.10b，与 net_request_retry 的退避策略**故意不同**）：
 *   第一次失败 && 已耗时 < 单次超时  且  剩余预算 > 0
 *   → 用 `min(单次超时, 剩余预算)` 立刻重来，不退避。
 *
 * 为什么不走 net_request_retry：那条路会 `vTaskDelay(500~30000ms)` 退避，
 * 而 voice 任务头上挂着 10s 的 wdt，且用户在屏前等 —— 一次 500ms 的退避就足以
 * 让「等一下就好」变成「它是不是坏了」。这里宁可立刻重试一次、总时长封在 6.5s。
 */
app_err_t net_voice_query(const uint8_t *wav, size_t wav_len, uint32_t audio_ms,
                          const char *idem_key, uint32_t timeout_ms,
                          app_http_resp_t *resp);

app_err_t net_time_sync(void);

#ifdef __cplusplus
}
#endif
