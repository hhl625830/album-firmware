/**
 * app_photo.c — 命令执行链路的真实端口与任务（技术方案 §4.8）
 *
 * 分工：
 *   - `cmd_exec.c` 决定**下一步做什么**（纯逻辑，host 上单测）；
 *   - 本文件把「拉 pending / 换凭证 / 下载 / 落盘 / 交展示 / ack」做成端口，
 *     跑在 `photo` 任务（CPU0，优先级 5）里。
 *
 * 两个边界（都不在本文件里）：
 *   1. 落盘与缓存策略：`app_storage`（cache_fs / cache_index）负责路径、原子 rename、
 *      启动重建与双阈值淘汰。本文件只调用，不重复判断 —— 包括「登记索引」这件事，
 *      因为索引与文件必须由同一个主人一起更新，否则掉电后就会出现幽灵条目；
 *   2. JPEG 解码：随显示通路（§4.4 硬件解码器 → PSRAM 帧缓冲 → LVGL）一起落地，
 *      本域只保证「照片已落盘且已钉住」，再播报 EV_PHOTO_READY。
 */
#include "app_photo.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_system.h" /* esp_restart：解绑的最后一步 */
#include "nvs_flash.h"

#include "app_core.h"
#include "app_json.h"
#include "browse.h"
#include "display_config.h"
#include "slideshow.h"
#include "app_net.h"
#include "app_storage.h"
#include "cache_fs.h"
#include "cache_index.h"
#include "cmd_exec.h"
#include "cmd_gate.h"

static const char *TAG = "app_photo";

#define PENDING_URL_MAX    384U
#define PENDING_MAX_CMDS    20U /* 与后端单批上限一致 */
#define ASSET_IDS_MAX       20U /* 一条命令最多带 20 个 asset */
#define PHOTO_CHUNK_BYTES 4096U
#define DOWNLOAD_TIMEOUT_MS 8000

/* 「相纸心智」：记住最后一次上屏的照片，开机无声恢复，像一张不会断电的相片。
 * 独立 NVS 命名空间，不碰 app_net 的凭据（换户只清这一个 key，不动配网/令牌）。
 * 串户硬底线：asset_id 只在「本户缓存里确实有这张」时才恢复，且换户 purge 必须清 key。 */
#define PHOTO_NVS_NS        "app_photo"
#define PHOTO_NVS_KEY_LAST  "last_asset"

static cmd_exec_t       s_exec;
static cmd_exec_ports_t s_ports;
static char             s_cur_asset[CE_ASSET_ID_MAX]; /* 已钉住的照片，用于解钉上一张 */
static volatile uint32_t s_expected_render_revision;
static portMUX_TYPE      s_render_result_lock = portMUX_INITIALIZER_UNLOCKED;
static bool              s_render_result_pending;
static uint32_t          s_render_result_revision;
static bool              s_render_result_success;

/**
 * 待处理的点选请求（候选总下标），-1 = 无。
 *
 * 为什么不在事件回调里直接取图：回调跑在 app_core 分发任务里，取图是
 * 「HTTP + 落盘」级别的阻塞操作，会把整个事件总线一起堵死。
 * 所以回调只记账 + 叫醒 photo 任务，真正的取图在任务里做。
 */
static volatile int16_t s_pending_select = -1;

/**
 * 待处理的「浏览缓存」请求（EV_PHOTO_BROWSE），-1 = 无。取值即方向
 * （APP_BROWSE_DIR_*）。
 *
 * 与 s_pending_select 同一个理由：事件回调跑在 app_core 分发任务里，而浏览要读
 * 缓存索引、调用 photo_show（pin/unpin + NVS 写），不能在回调里做。
 * 用 volatile + __atomic：写者（分发任务）与读者（photo 任务）可能在不同核上。
 */
static volatile int16_t s_pending_browse = -1;

/**
 * 解绑请求（用户在确认弹窗上点了「解除」）。
 *
 * 与 s_pending_select 同一个理由：事件回调不能做阻塞事（这里要做一次 HTTP
 * 通知 + 全缓存清空 + NVS 擦除），所以回调只置位 + 叫醒任务。
 * 用 __atomic 而不是普通 bool：写者（分发任务）与读者（photo 任务）在不同核上。
 */
static bool s_unbind_requested;

/* ------------------------------------------------------------------ pending */

/* 路径拼装的唯一入口：字段名写错在这里，别散落在各处 snprintf */
static void pending_path(char *buf, size_t cap, unsigned idx, const char *field)
{
    snprintf(buf, cap, "commands[%u].%s", idx, field);
}

static ce_result_t parse_one(const char *body, size_t len, unsigned idx, cmd_exec_job_t *out)
{
    char path[64];
    memset(out, 0, sizeof(*out));

    pending_path(path, sizeof(path), idx, "command_id");
    if (app_json_get_str(body, len, path, out->command_id, sizeof(out->command_id), NULL) != APP_OK) {
        return CE_EMPTY;
    }
    pending_path(path, sizeof(path), idx, "generation");
    if (app_json_get_u64(body, len, path, &out->generation) != APP_OK) {
        return CE_EMPTY;
    }
    pending_path(path, sizeof(path), idx, "type");
    if (app_json_get_str(body, len, path, out->type, sizeof(out->type), NULL) != APP_OK) {
        return CE_EMPTY; /* 没有类型的命令无法执行，也不能猜 */
    }

    pending_path(path, sizeof(path), idx, "asset_ids");
    size_t n = 0;
    if (app_json_array_len(body, len, path, &n) != APP_OK || n == 0) {
        /* purge_all 这类命令本来就没有 asset_ids；count=0 由执行机判为「无法展示」 */
        return CE_OK;
    }
    if (n > ASSET_IDS_MAX) {
        n = ASSET_IDS_MAX;
    }
    out->count = (uint16_t)n;

    char elem[96];
    snprintf(elem, sizeof(elem), "%s[0]", path);
    if (app_json_get_str(body, len, elem, out->asset_id, sizeof(out->asset_id), NULL) != APP_OK) {
        return CE_EMPTY;
    }
    return CE_OK;
}

static ce_result_t port_poll(void *user, cmd_exec_job_t *out)
{
    (void)user;

    /* 没有凭据就别敲门：换令牌必然失败，还会把错误日志刷满 */
    if (!net_is_paired()) {
        return CE_UNPAIRED;
    }
    if (!net_is_online()) {
        return CE_OFFLINE;
    }

    char url[PENDING_URL_MAX];
    snprintf(url, sizeof(url), "%s/v1/devices/pending", net_base_url());

    app_http_req_t rq = { .method = "GET", .url = url, .auth_scheme = "Device" };
    app_http_resp_t rs = {0};
    const app_err_t err = net_request_retry(&rq, &rs, 2);
    const int status = rs.status;

    if (err != APP_OK) {
        http_resp_free(&rs);
        /* 凭据被作废（解绑 / secret 失效）以 APP_ERR_AUTH 收场：token 轮换 401、
         * 或业务 401 换新令牌后仍 401。这必须回配对页，不能当普通网络抖动无限重试
         * （真机实测：解绑后设备会一直 401 刷屏，永远回不到配对页）。 */
        if (err == APP_ERR_AUTH || status == 404) {
            return CE_FATAL; /* 设备被解绑：上层清命令窗口并提示重新绑定 */
        }
        if (status == 401 || status == 403) {
            return CE_UNPAIRED;
        }
        return (err == APP_ERR_OFFLINE) ? CE_OFFLINE : CE_RETRY;
    }

    const char *body = (const char *)rs.buf;
    const size_t len = rs.len;
    ce_result_t result = CE_RETRY;

    /* display_config 是 pending 的可选展示配置快照：非命令、不 ack、存 RAM。
     * 解析失败（非法整份作废）由 display_config 自己保留上次有效值，这里不产事件；
     * 成功**且内容真变了**才投 EV_DISPLAY_CONFIG。
     *
     * 为什么必须判变化：pending 每 3s 轮询一次，云端几乎每次都原样重发这份配置。
     * 旧实现「解析成功就投事件」，消费方（轮播）每次重init → 节拍每 3s 归零，
     * 自动换图间隔永远攒不够，轮播名存实亡。 */
    const display_config_t before = *display_config_snapshot();
    if (display_config_parse(body, len, NULL) == APP_OK &&
        display_config_changed(&before, display_config_snapshot())) {
        app_event_t ev = {0};
        ev.id = EV_DISPLAY_CONFIG;
        (void)app_event_post(&ev);
    }

    size_t n = 0;
    if (app_json_array_len(body, len, "commands", &n) == APP_OK) {
        if (n == 0) {
            result = CE_EMPTY;
        } else {
            if (n > PENDING_MAX_CMDS) {
                n = PENDING_MAX_CMDS;
            }
            result = CE_EMPTY; /* 全批都是坏条目时按空队列处理，不在这里空转 */
            for (unsigned i = 0; i < (unsigned)n; i++) {
                cmd_exec_job_t job;
                if (parse_one(body, len, i, &job) == CE_OK) {
                    /* 一次只交一条：执行完 ack 之后再拉，服务端只会返回未 ack 的，
                     * 于是「排空队列」不需要本地缓存批次，也不会漏掉新插入的命令。 */
                    *out = job;
                    result = CE_OK;
                    break;
                }
                APP_LOGW(TAG, "pending_skip", "index=%u", i);
            }
        }
    } else {
        APP_LOGW(TAG, "pending_parse_fail", "len=%u", (unsigned)len);
    }

    http_resp_free(&rs);
    return result;
}

/* ------------------------------------------------------------------ ticket */

static ce_result_t port_ticket(void *user, const char *asset_id, const char *layer,
                               char *url, size_t cap, uint32_t *ttl_s)
{
    (void)user;
    const app_err_t err = net_ticket_get(asset_id, layer, url, cap, ttl_s);
    if (err == APP_OK) {
        return CE_OK;
    }
    if (err == APP_ERR_NOT_FOUND) {
        return CE_FATAL; /* 照片已被删除：重试无用，必须 ack 掉 */
    }
    if (err == APP_ERR_OFFLINE) {
        return CE_OFFLINE;
    }
    if (err == APP_ERR_AUTH) {
        return CE_UNPAIRED;
    }
    return CE_RETRY;
}

/* ---------------------------------------------------------------- download */

/**
 * 预签名 URL 是匿名的（签名在 query 里），所以这里直接用 esp_http_client 流式落盘，
 * 不走 app_net 的「整包进 PSRAM」路径 —— L1 约 300KB，整包缓冲既浪费又会被 64KB 上限挡住。
 *
 * 按层取：候选条要的是 L2（≈8KB），主图要的是 L1。两条路共用这个函数，
 * 是为了让「断点续传的 offset」与「Range 被忽略后从头覆盖」这类判断只有一份实现。
 */
static ce_result_t download_layer(const char *asset_id, const char *layer,
                                  const char *url, uint32_t *bytes)
{
    if (url == NULL || url[0] == '\0') {
        return CE_FATAL; /* 端口接线错误，重试也不会好 */
    }

    uint32_t offset = 0;
    if (cache_part_size(asset_id, layer, &offset) != APP_OK) {
        offset = 0; /* 没有半成品就从头下 */
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = DOWNLOAD_TIMEOUT_MS,
        .buffer_size = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        return CE_RETRY;
    }

    char range[40];
    if (offset > 0) {
        snprintf(range, sizeof(range), "bytes=%u-", (unsigned)offset);
        esp_http_client_set_header(cli, "Range", range);
    }

    if (esp_http_client_open(cli, 0) != ESP_OK) {
        esp_http_client_cleanup(cli);
        return CE_OFFLINE;
    }
    (void)esp_http_client_fetch_headers(cli);
    const int status = esp_http_client_get_status_code(cli);

    if (status == 404) {
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return CE_FATAL; /* 凭证有效但对象不在：照片真的没了 */
    }
    if (status != 200 && status != 206) {
        /* 401/403 = 预签名过期，5xx = 存储端抖动：都是「重来就好」，绝不能 ack */
        APP_LOGW(TAG, "download_status", "status=%d", status);
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return CE_OFFLINE;
    }
    if (status == 200 && offset > 0) {
        offset = 0; /* 服务端忽略了 Range：从头覆盖写，否则文件尾部会残留旧数据 */
    }

    /* 4KB 放静态区而不是栈上：photo 任务栈 10KB，且这块只在本任务用 */
    static uint8_t chunk[PHOTO_CHUNK_BYTES];
    uint32_t total = offset;
    ce_result_t result = CE_OK;
    bool completed = true;

    for (;;) {
        const int n = esp_http_client_read(cli, (char *)chunk, sizeof(chunk));
        if (n < 0) {
            result = CE_OFFLINE;
            completed = false;
            break;
        }
        if (n == 0) {
            break; /* 读完 */
        }
        const app_err_t werr = cache_put_part(asset_id, layer, total, chunk, (size_t)n);
        if (werr != APP_OK) {
            APP_LOGW(TAG, "part_write_fail", "off=%u len=%d err=%d", (unsigned)total, n, (int)werr);
            /* 没空间是真没法继续；其余按临时失败处理，下一轮从断点续传 */
            result = (werr == APP_ERR_NO_SPACE) ? CE_FATAL : CE_OFFLINE;
            completed = false;
            break;
        }
        total += (uint32_t)n;
    }

    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);

    if (!completed) {
        return result;
    }
    if (total == 0) {
        return CE_RETRY; /* 拿了个空对象：不像网络问题，原地再来一次 */
    }
    *bytes = total;
    return CE_OK;
}

/* ------------------------------------------------------------------ commit */

static ce_result_t commit_layer(const char *asset_id, const char *layer, uint32_t bytes)
{
    /* L1 是预签名直下，服务端不给摘要 —— 完整性靠 HTTPS 加长度校验，
     * 长度不一致由 cache_fs 删掉分片并返回 HASH_MISMATCH（重下一轮才有意义）。
     * 不用对象存储 ETag 对账：分片上传的 ETag 不是 md5，拿它校验会在换存储后静默失效。 */
    const app_err_t err = cache_commit(asset_id, layer, bytes);
    if (err == APP_OK) {
        return CE_OK;
    }
    if (err == APP_ERR_MOUNT) {
        return CE_OFFLINE; /* 没有 SD：换卡/重启后同一张图还能回来，绝不能 ack */
    }
    if (err == APP_ERR_HASH_MISMATCH || err == APP_ERR_NOT_CACHED) {
        return CE_RETRY; /* 字节不对或分片没了：重下一轮 */
    }
    if (err == APP_ERR_NO_SPACE) {
        return CE_FATAL; /* 清完缓存也放不下这张图：再试一万次也一样，ack 掉别堵队头 */
    }
    return CE_FATAL;
}

/* 命令执行机的端口签名不带层：展示链路永远只有 L1。
 * 候选缩略图走 download_layer / commit_layer 直调（那是域内预取，不属于命令语义）。 */
static ce_result_t port_download(void *user, const char *asset_id, const char *url, uint32_t *bytes)
{
    (void)user;
    return download_layer(asset_id, APP_CACHE_LAYER_L1, url, bytes);
}

static ce_result_t port_commit(void *user, const char *asset_id, uint32_t bytes)
{
    (void)user;
    return commit_layer(asset_id, APP_CACHE_LAYER_L1, bytes);
}

/* ----------------------------------------------------------------- reserve */

static ce_result_t port_reserve(void *user, uint32_t need_bytes)
{
    (void)user;

    /* 没有 SD 就无法落盘。按临时失败处理（不 ack）：换卡/重启后同一张照片还能回来，
     * 而 ack 掉就再也不会回来 —— 手机上显示「已设置」，相框永远停在旧图。 */
    if (!storage_is_mounted()) {
        return CE_OFFLINE;
    }

    uint16_t count = 0;
    uint32_t used = 0;
    uint32_t free_bytes = 0;
    if (cache_stats(&count, &used, &free_bytes) != APP_OK) {
        return CE_OFFLINE;
    }
    if (free_bytes >= need_bytes) {
        return CE_OK;
    }

    size_t freed = 0;
    const app_err_t err = cache_lru_evict(need_bytes - free_bytes, &freed);
    if (err != APP_OK) {
        return CE_FATAL; /* 能淘汰的都淘汰了还不够：这张图本机放不下 */
    }
    return CE_OK;
}

/* ------------------------------------------------- 最后一张照片（相纸心智） */

/**
 * 记录最后一次上屏的 asset_id。写失败只记日志、不影响展示 —— NVS 满不该让
 * 一张已经解好码的照片上不了屏（存储是辅助，不是主链路的前置）。
 * 调用者必须传已通过 cfs_id_valid 的 id：这里不再重复校验，避免两套规则漂移。
 */
static void last_asset_store(const char *asset_id)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(PHOTO_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        APP_LOGW(TAG, "last_store_open_fail", "err=%d", (int)err);
        return;
    }
    err = nvs_set_str(h, PHOTO_NVS_KEY_LAST, asset_id);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        APP_LOGW(TAG, "last_store_fail", "err=%d", (int)err);
    }
}

/** 换户时清除：否则新户开机恢复出上一户的照片 = 串户，硬底线 */
static void last_asset_clear(void)
{
    nvs_handle_t h;
    if (nvs_open(PHOTO_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    (void)nvs_erase_key(h, PHOTO_NVS_KEY_LAST);
    (void)nvs_commit(h);
    nvs_close(h);
}

/* ------------------------------------------------------------------- purge */

static ce_result_t port_purge(void *user)
{
    (void)user;
    const app_err_t err = cache_purge_household();
    if (err == APP_OK) {
        s_cur_asset[0] = '\0';
        (void)app_state_set_current_asset("");
        last_asset_clear(); /* 与清缓存同一事务语义：清了图就必须清「要恢复哪张」 */
        return CE_OK;
    }
    return (err == APP_ERR_NOT_SUPPORTED) ? CE_OFFLINE : CE_RETRY;
}

/* -------------------------------------------------------------------- show */

static ce_result_t port_show(void *user, const char *asset_id, uint32_t *revision)
{
    (void)user;
    if (revision == NULL) {
        return CE_FATAL;
    }

    app_state_t state;
    if (app_state_get(&state) != APP_OK) {
        return CE_RETRY;
    }
    uint32_t next_revision = state.cur_asset_revision + 1U;
    if (next_revision == 0U) {
        next_revision++;
    }

    if (s_cur_asset[0] != '\0' && strcmp(s_cur_asset, asset_id) != 0) {
        (void)cache_index_pin(s_cur_asset, false); /* 上一张可以淘汰了 */
    }
    const app_err_t err = cache_index_pin(asset_id, true); /* 屏上这张永不淘汰 */
    if (err != APP_OK) {
        return CE_FATAL;
    }
    __atomic_store_n(&s_expected_render_revision, next_revision, __ATOMIC_RELEASE);
    if (app_state_set_current_asset(asset_id) != APP_OK) {
        __atomic_store_n(&s_expected_render_revision, 0U, __ATOMIC_RELEASE);
        return CE_RETRY;
    }
    snprintf(s_cur_asset, sizeof(s_cur_asset), "%s", asset_id);
    *revision = next_revision;
    last_asset_store(asset_id); /* 相纸心智：掉电/重启后还能从上次的画面醒来 */

    /*
     * 关键通知：上面的 app_state_set_current_asset() 只改了运行态，**ui_model 的
     * asset 字段仍停在 EV_PHOTO_LOADING 时的空串**（那条事件刚把它清空）。
     * 不补这一下，app_display 的 post_photo_render_result() 会因为
     * `snap.asset_id[0] == '\0'` 永远不触发 → cmd_exec 卡在 CE_RENDER 直到
     * 20s deadline → ack failed + EV_PHOTO_FAIL 弹 12s 故障页；故障页退出后
     * 才解码出图，用户看到的就是「先说无法解码，几秒后相框又亮了」。
     *
     * 缓存命中路径不会发 LOADING，所以旧代码只在**新照片**上必现。
     * 这里复用 EV_PHOTO_LOADING（语义：asset 已确定、像素还在准备），
     * 它会 refresh_asset_from_state() 把 asset 填回并把故障页让位。
     */
    {
        app_event_t ev = {0};
        ev.id = EV_PHOTO_LOADING;
        (void)app_event_post(&ev);
    }
    return CE_OK;
}

/* --------------------------------------------------------------------- ack */

static ce_result_t port_ack(void *user, const char *command_id, uint64_t generation,
                            ce_ack_result_t result)
{
    (void)user;

    char url[PENDING_URL_MAX];
    snprintf(url, sizeof(url), "%s/v1/devices/pending/%s/ack", net_base_url(), command_id);

    char idem[64]; /* 幂等键用 command_id：同一条命令重复 ack 只会生效一次 */
    snprintf(idem, sizeof(idem), "ack-%s", command_id);

    const char *result_text = "ignored";
    if (result == CE_ACK_DISPLAYED) {
        result_text = "displayed";
    } else if (result == CE_ACK_FAILED) {
        result_text = "failed";
    }
    char body[48];
    const int body_len = snprintf(body, sizeof(body), "{\"result\":\"%s\"}", result_text);
    if (body_len < 0 || (size_t)body_len >= sizeof(body)) {
        return CE_FATAL;
    }
    app_http_req_t rq = {
        .method = "POST",
        .url = url,
        .auth_scheme = "Device",
        .idem_key = idem,
        .content_type = "application/json",
        .body = (const uint8_t *)body,
        .body_len = (size_t)body_len,
    };

    app_http_resp_t rs = {0};
    const app_err_t err = net_request_retry(&rq, &rs, 2);
    const int status = rs.status;
    http_resp_free(&rs);

    if (err == APP_OK) {
        APP_LOGI(TAG, "cmd_acked", "gen=%llu", (unsigned long long)generation);
        return CE_OK;
    }
    if (status == 404) {
        return CE_FATAL;
    }
    if (status == 401 || status == 403) {
        return CE_UNPAIRED;
    }
    return CE_RETRY;
}

static bool port_cached(void *user, const char *asset_id)
{
    (void)user;
    return cache_index_find(asset_id) >= 0;
}

/* -------------------------------------------------------------------- emit */

static void port_emit(void *user, ce_signal_t sig)
{
    (void)user;
    app_event_t ev = {0};

    switch (sig) {
    case CE_SIG_CMD_ACCEPTED:
        APP_LOGI(TAG, "cmd_exec", "stage=accepted");
        return; /* 只是日志：命令在域内闭环，不必再往事件总线上放一条 */
    case CE_SIG_CMD_ACKED:
        APP_LOGI(TAG, "cmd_exec", "stage=acked");
        return;

    case CE_SIG_PHOTO_LOADING:
        /* 命令要下载 L1：先把「屏上是哪张」置空，ui_model 才会重画占位。
         * 不清这一格的话 refresh_asset_from_state 会按旧 asset 再渲染一遍旧图，
         * 屏幕上什么都不会变 —— 等于没播报。与本地点选 show_asset() 的加载态
         * 走同一条路径，两处行为必须一致。
         * 注意：s_cur_asset 故意不清，它记的是 pin 账本，port_show 还要靠它解 pin。 */
        (void)app_state_set_current_asset("");
        ev.id = EV_PHOTO_LOADING;
        (void)app_event_post(&ev);
        return;

    case CE_SIG_PHOTO_READY:
        ev.id = EV_PHOTO_READY;
        (void)app_event_post(&ev);
        /* A04：命令链 show_assets 上屏成功 = 新照到达，另投一条「提示」值事件。
         * 它只让 disp_policy 画非阻断角标，**不改 scene、不覆盖正文**；
         * 本地点选（photo_show）与检索结果不走 CE_SIG_PHOTO_READY，不产生提示。 */
        {
            app_event_t hint = {0};
            hint.id = EV_NEW_PHOTO_HINT;
            (void)app_event_post(&hint);
        }
        return;

    case CE_SIG_PHOTO_FAIL:
        ev.id = EV_PHOTO_FAIL;
        (void)app_event_post(&ev);
        return;

    case CE_SIG_DEVICE_UNBOUND:
        APP_LOGE(TAG, "device_unbound", "need_rebind=1");
        /* 远端已解绑（凭据被作废）：复用本地解绑的收尾——清凭据、清照片缓存、
         * 重启进配对页。不弹确认框：用户没做过这个操作，无从「确认」，直接收尾；
         * run_unbind_local 里的 net_self_unbind 是 best-effort，凭据已被拒时失败也无妨。 */
        __atomic_store_n(&s_unbind_requested, true, __ATOMIC_RELEASE);
        return;

    default:
        return;
    }
}

/* -------------------------------------------------------------------- 任务 */

/* ------------------------------------------------------- 点选（本地取图） */

/**
 * 按需取一张候选照片。与命令执行机**复用同一组端口**，不再写第二套
 * ticket/download/commit 序列 —— 两条实现迟早在重试、Range 起点与淘汰上
 * 给出不同答案，而那时两张照片看起来都「下下来了」。
 *
 * 与命令链路唯一的区别：没有 command 可 ack。失败就是失败，用户再点一次即可，
 * 不需要 ack 去抑制服务端重投。
 */
static ce_result_t photo_fetch(const char *asset_id)
{
    ce_result_t step = port_reserve(NULL, CE_RESERVE_BYTES);
    if (step != CE_OK) {
        return step;
    }

    char     url[CE_URL_MAX];
    uint32_t ttl_s = 0;
    step = port_ticket(NULL, asset_id, CE_LAYER_L1, url, sizeof(url), &ttl_s);
    if (step != CE_OK) {
        return step;
    }

    uint32_t bytes = 0;
    step = port_download(NULL, asset_id, url, &bytes);
    if (step != CE_OK) {
        return step;
    }
    return port_commit(NULL, asset_id, bytes);
}

/**
 * 把一张图推到屏上：已缓存就直接上屏（命中缓存还要一次网络往返，等于让用户
 * 为本地操作等待）；未缓存则先进加载态再取。
 *
 * 「点选」与「检索后自动展示第一张」都调这个函数 —— 两条路径的差别只在
 * asset_id 从哪儿来（候选表 / 刚解析出的检索结果），取图与状态迁移必须一致。
 */
static void show_asset(const char *asset_id)
{
    if (cache_index_find(asset_id) >= 0) {
        (void)photo_show(asset_id);
        return;
    }

    /* 未缓存：先让屏进入加载态。否则用户盯着上一张图等 1~3 秒，
     * 与「点了没反应」在体感上无法区分。 */
    (void)app_state_set_current_asset("");
    app_event_t lev = {0};
    lev.id = EV_PHOTO_LOADING;
    (void)app_event_post(&lev);

    const ce_result_t r = photo_fetch(asset_id);
    if (r == CE_OK) {
        (void)photo_show(asset_id);
        return;
    }

    APP_LOGW(TAG, "select_fetch_fail", "asset=%.8s r=%d", asset_id, (int)r);
    app_event_t fev = {0};
    fev.id = EV_PHOTO_FAIL;
    (void)app_event_post(&fev);
}

/**
 * 处理一次点选。跑在 photo 任务里（与命令执行机同一个任务，天然串行）。
 */
static void run_select(uint8_t index)
{
    char asset_id[CE_ASSET_ID_MAX];
    if (app_cand_at(index, asset_id, sizeof(asset_id)) != APP_OK) {
        /* 候选表已被新一轮检索替换：点选指向的东西不存在了。静默丢弃 ——
         * 报错只会让用户以为自己点坏了。 */
        APP_LOGW(TAG, "select_stale", "index=%u", (unsigned)index);
        return;
    }
    show_asset(asset_id);
}

/* ------------------------------------------------- 浏览已缓存照片（左右滑） */

/**
 * 处理一次「浏览缓存」请求（EV_PHOTO_BROWSE）。
 *
 * 与点选的区别只有一处，但很关键：**浏览的对象必定已在缓存里**（索引只记 L1），
 * 所以这条路径不需要 reserve / ticket / download / ack，`show_asset` 会直接命中
 * `photo_show` 上屏 —— 滑一下的响应时间是一次 pin/unpin 加一次 NVS 写，
 * 而不是一次 HTTP。仍然复用 show_asset 而不是直调 photo_show，是为了让「上屏」
 * 只有一条实现：将来若上屏前要先解码/预热，两处不会走出不同行为。
 *
 * 下标推进全部交给纯函数 browse_step（app_photo/include/browse.h，host 上穷举过
 * 0 张 / 1 张 / 当前不在索引 / 首尾环绕）。本函数只负责「读快照 → 取 asset → 上屏」。
 */
static void run_browse(uint8_t dir)
{
    /* s_cur_asset 是「屏上目前是哪一张」的唯一 RAM 副本（port_show 写、purge 清）；
     * 空串表示还没上过图 —— 交给 browse_step 的「无当前」分支（NEXT→最新、PREV→最旧） */
    const char *cur = s_cur_asset;

    const size_t n = cache_index_count();
    if (n < 2U) {
        /* 0 张：没有可看的；1 张：滑了也换不了。都只留痕、不动屏幕 ——
         * 此刻屏上的东西是对的，不该因为一次滑动把它打成加载态。 */
        APP_LOGI(TAG, "browse_skip", "count=%u dir=%u", (unsigned)n, (unsigned)dir);
        return;
    }

    const int rank = (cur[0] != '\0') ? cache_index_rank(cur) : -1;
    const int next = browse_step((int)n, rank, dir);
    if (next < 0) {
        APP_LOGW(TAG, "browse_step_fail", "count=%u rank=%d dir=%u", (unsigned)n, rank, (unsigned)dir);
        return;
    }

    char id[APP_CACHE_ID_MAX];
    const app_err_t aerr = cache_index_asset_at((uint16_t)next, id, sizeof(id));
    if (aerr != APP_OK) {
        /* 刚读完 rank，索引又被淘汰改动过（另一条路径可能正在腾空间）：
         * 这一下滑动作废。不重试 —— 用户再滑一次就拿到新的快照。 */
        APP_LOGW(TAG, "browse_miss", "ordinal=%d count=%u err=%d", next, (unsigned)n, (int)aerr);
        return;
    }
    if (cur[0] != '\0' && strcmp(id, cur) == 0) {
        /* 只有一张有效（或索引在两次读之间变了）：屏上已经就是这张 */
        APP_LOGI(TAG, "browse_same", "asset=%.8s", id);
        return;
    }

    APP_LOGI(TAG, "browse_show", "dir=%u ordinal=%d count=%u cur=%.8s next=%.8s",
             (unsigned)dir, next, (unsigned)n, cur, id);
    show_asset(id);
}

/* ------------------------------------------------ 检索一轮：上屏 + 缩略图预取 */

/**
 * 一轮检索的预取计划。
 *
 * 顺序是**先上屏、再补缩略图**：检索结果到达时屏还停在「正在查找」，
 * 用户看不到任何东西；而缩略图只影响候选条好不好看，晚几百毫秒无所谓。
 *
 * L2 不进缓存索引（索引只认 L1），所以它没有 LRU 可依靠：
 * 谁写进来谁负责清。规则是「新一轮里不再出现 → 删掉」，
 * 于是 L2 的常驻量被约束在 ≤ 一页格数（9 张 × ≈8KB）。
 */
#define PF_MAX APP_SEARCH_MAX

typedef struct {
    bool    active;
    bool    show_first; /* 第 0 张还没上屏 */
    uint8_t count;
    char    id[PF_MAX][APP_SEARCH_ID_MAX];
    uint8_t done[PF_MAX]; /* 该张的 L2 已处理（成功或放弃），不再重试 */
} pf_round_t;

static pf_round_t s_round;

/* 上一轮用过的 asset：新一轮里不再出现时删掉它们的 L2 */
static char    s_prev[PF_MAX][APP_SEARCH_ID_MAX];
static uint8_t s_prev_count;

/* 事件回调写、photo 任务取：单写单读，靠临界区保证一致性 */
static char          s_inbox[PF_MAX][APP_SEARCH_ID_MAX];
static uint8_t       s_inbox_count;
/* true = 这是一轮**结果**（可以据此清理上一轮的 L2）；false = 开始/未找到/降级 */
static bool          s_inbox_is_result;
static bool          s_inbox_pending;
static portMUX_TYPE  s_inbox_lock = portMUX_INITIALIZER_UNLOCKED;

/** 取走回调攒下的候选；返回 true 表示轮次已切换 */
static bool pf_apply_inbox(void)
{
    char    ids[PF_MAX][APP_SEARCH_ID_MAX];
    uint8_t n        = 0;
    bool    pending  = false;
    bool    is_result = false;

    taskENTER_CRITICAL(&s_inbox_lock);
    if (s_inbox_pending) {
        memcpy(ids, s_inbox, sizeof(ids));
        n             = s_inbox_count;
        is_result     = s_inbox_is_result;
        s_inbox_pending = false;
        pending       = true;
    }
    taskEXIT_CRITICAL(&s_inbox_lock);

    if (!pending) {
        return false;
    }

    if (is_result) {
        /* 旧一轮里不再出现的资产：删 L2。缩略图没有索引条目，不删就随每次检索无限长。
         *
         * **只在「结果」上做，不在 START / NOT_FOUND / DEGRADED 上做**：
         * 一次检索的序列是 START → RESULT，若 START 也清，结果是先把刚下过的
         * 缩略图全删掉、紧接着又全量重下（每轮多 14 次 HTTP 与 ~40KB 写入）。
         * 而「没找到」本来就不该处置已有的缩略图 —— 下一轮很可能还是这几张。 */
        for (uint8_t i = 0; i < s_prev_count; i++) {
            bool keep = false;
            for (uint8_t j = 0; j < n; j++) {
                if (strcmp(s_prev[i], ids[j]) == 0) {
                    keep = true;
                    break;
                }
            }
            if (!keep) {
                (void)cache_discard(s_prev[i], APP_CACHE_LAYER_L2);
            }
        }
        memset(s_prev, 0, sizeof(s_prev));
        s_prev_count = n;
        for (uint8_t i = 0; i < n; i++) {
            memcpy(s_prev[i], ids[i], APP_SEARCH_ID_MAX);
        }
    }

    memset(&s_round, 0, sizeof(s_round));
    s_round.count      = n;
    s_round.active     = (n > 0U);
    s_round.show_first = (n > 0U);
    for (uint8_t i = 0; i < n; i++) {
        memcpy(s_round.id[i], ids[i], APP_SEARCH_ID_MAX);
    }

    /* 旧点选指向的是已被替换的候选表，作废 */
    __atomic_store_n(&s_pending_select, (int16_t)-1, __ATOMIC_RELEASE);

    APP_LOGI(TAG, "search_round", "count=%u prev=%u result=%d", (unsigned)n,
             (unsigned)s_prev_count, (int)is_result);
    return true;
}

/** 取一张候选的 L2 缩略图（已在盘上就跳过）。失败不重试：换一轮才重来 */
static void prefetch_thumb(const char *asset_id)
{
    /* 用 cache_has 而不是 cache_path：后者只拼路径，文件不在也返回 OK，
     * 于是这里会「以为已有、直接跳过」，而 display 真去读时是 NOT_CACHED */
    bool have = false;
    if (cache_has(asset_id, APP_CACHE_LAYER_L2, &have) == APP_OK && have) {
        return;
    }

    char     url[CE_URL_MAX];
    uint32_t ttl_s = 0;
    ce_result_t r = port_ticket(NULL, asset_id, APP_CACHE_LAYER_L2, url, sizeof(url), &ttl_s);
    if (r != CE_OK) {
        /* 票据失败必须留痕：这里静默的话，症状是「候选条一直是空卡片」，
         * 而屏幕上没有任何东西能指向「凭证那一步就没过」 */
        APP_LOGW(TAG, "thumb_ticket_fail", "asset=%.8s r=%d", asset_id, (int)r);
        return;
    }

    uint32_t bytes = 0;
    r = download_layer(asset_id, APP_CACHE_LAYER_L2, url, &bytes);
    if (r != CE_OK) {
        APP_LOGW(TAG, "thumb_fail", "asset=%.8s r=%d", asset_id, (int)r);
        return;
    }
    r = commit_layer(asset_id, APP_CACHE_LAYER_L2, bytes);
    if (r != CE_OK) {
        APP_LOGW(TAG, "thumb_commit_fail", "asset=%.8s r=%d bytes=%u", asset_id, (int)r,
                 (unsigned)bytes);
        return;
    }
    APP_LOGI(TAG, "thumb_ready", "asset=%.8s bytes=%u", asset_id, (unsigned)bytes);
}

/**
 * 做一件预取工作（最多一次网络往返），做了就返回 true。
 *
 * 一次只做一件：命令 poll 与点选都排在同一个任务里，一口气把 9 张缩略图做完
 * 会让「手机刚推的照片」最多晚 1~2 秒才开始处理。
 */
static bool pf_step(void)
{
    if (!s_round.active) {
        return false;
    }

    if (s_round.show_first) {
        s_round.show_first = false;
        show_asset(s_round.id[0]);
        return true;
    }

    for (uint8_t i = 0; i < s_round.count; i++) {
        if (s_round.done[i]) {
            continue;
        }
        s_round.done[i] = 1U;
        prefetch_thumb(s_round.id[i]);
        return true;
    }

    s_round.active = false;
    APP_LOGI(TAG, "round_done", "count=%u", (unsigned)s_round.count);
    return false;
}

static void on_select(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_UI_SELECT) {
        return;
    }
    __atomic_store_n(&s_pending_select, (int16_t)ev->p.raw[0], __ATOMIC_RELEASE);
    (void)app_task_notify(APP_TASK_PHOTO);
}

/**
 * 观看态左右滑 → 记账 + 叫醒 photo 任务（真正干活在 run_browse）。
 *
 * 只认 len >= 1：没有载荷就不知道往哪个方向翻，猜一个方向等于替用户决定看哪张。
 */
static void on_browse(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_PHOTO_BROWSE) {
        return;
    }
    if (ev->len == 0) {
        APP_LOGW(TAG, "browse_bad_payload", "len=0");
        return;
    }
    __atomic_store_n(&s_pending_browse, (int16_t)ev->p.raw[0], __ATOMIC_RELEASE);
    (void)app_task_notify(APP_TASK_PHOTO);
}

/**
 * 检索事件 → 攒进 inbox，由任务决定怎么用。
 *
 * 为什么不在回调里直接开工：这里跑在事件分发任务（CPU1 / prio15）上，
 * 取图是「HTTP + 落盘」级别，会把整条总线按住。回调只做解析与记账 ——
 * 解析本身是纯 CPU，几十微秒。
 *
 * 为什么 photo 自己解析而不是去读 app_cand：两个订阅者对同一条事件的回调顺序
 * 没有契约。读别人的表就是赌它先跑；自己解析则谁先谁后都对。
 */
static void on_search(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL) {
        return;
    }

    char    ids[PF_MAX][APP_SEARCH_ID_MAX];
    uint8_t n = 0;
    memset(ids, 0, sizeof(ids));

    if (ev->id == EV_SEARCH_RESULT) {
        app_search_result_t parsed;
        memset(&parsed, 0, sizeof(parsed));
        const app_ref_t *h = (const app_ref_t *)ev->p.ptr;
        if (h != NULL &&
            app_search_parse(app_ref_data((app_ref_t *)h), app_ref_len(h), &parsed) == APP_OK) {
            n = parsed.count;
            memcpy(ids, parsed.asset_id, sizeof(ids));
        }
        /* 解析失败 → n 保持 0：这一轮当空轮处理，顺手停掉上一轮的预取 */
    }

    taskENTER_CRITICAL(&s_inbox_lock);
    memcpy(s_inbox, ids, sizeof(s_inbox));
    s_inbox_count     = n;
    s_inbox_is_result = (ev->id == EV_SEARCH_RESULT);
    s_inbox_pending   = true;
    taskEXIT_CRITICAL(&s_inbox_lock);

    (void)app_task_notify(APP_TASK_PHOTO);
}

static ce_result_t run_action(ce_action_t act)
{
    const cmd_exec_job_t *job = cmd_exec_job(&s_exec);

    switch (act) {
    case CE_ACT_POLL:
        return port_poll(s_ports.user, &s_exec.job); /* poll 端口负责填 job */
    case CE_ACT_RESERVE:
        return port_reserve(s_ports.user, CE_RESERVE_BYTES);
    case CE_ACT_TICKET:
        return port_ticket(s_ports.user, job->asset_id, CE_LAYER_L1,
                           s_exec.job.url, sizeof(s_exec.job.url), &s_exec.job.ttl_s);
    case CE_ACT_DOWNLOAD:
        return port_download(s_ports.user, job->asset_id, job->url, &s_exec.job.bytes);
    case CE_ACT_COMMIT:
        return port_commit(s_ports.user, job->asset_id, job->bytes);
    case CE_ACT_PURGE:
        return port_purge(s_ports.user);
    case CE_ACT_SHOW:
        return port_show(s_ports.user, job->asset_id, &s_exec.job.render_revision);
    case CE_ACT_ACK:
        return port_ack(s_ports.user, job->command_id, job->generation, s_exec.ack_result);
    case CE_ACT_WAIT_RENDER:
        return CE_OK;
    case CE_ACT_WAIT:
    default:
        return CE_OK;
    }
}

static const char *act_name(ce_action_t a)
{
    switch (a) {
    case CE_ACT_POLL:     return "poll";
    case CE_ACT_RESERVE:  return "reserve";
    case CE_ACT_TICKET:   return "ticket";
    case CE_ACT_DOWNLOAD: return "download";
    case CE_ACT_COMMIT:   return "commit";
    case CE_ACT_PURGE:    return "purge";
    case CE_ACT_SHOW:     return "show";
    case CE_ACT_ACK:      return "ack";
    case CE_ACT_WAIT_RENDER: return "wait_render";
    case CE_ACT_WAIT:
    default:              return "wait";
    }
}

/* ------------------------------------------------------------------ 解绑 */

/**
 * 设备端解绑（长按 → 弹窗确认 → 这里执行）。
 *
 * 顺序不是随便排的：
 *   1. 先通知服务端 —— 本地凭据一旦清掉，设备再也没法证明「这台就是我」，
 *      服务端那台相框会永远留在家里的设备列表里（幽灵设备），
 *      原主人点它下发命令永远没人执行，也永远不知道它已经不在了；
 *   2. 清照片缓存 —— 旧户的照片不该留给下一个主人，也不该在重新配对后
 *      被 photo_restore_last() 恢复上屏（串户）；
 *   3. 弃凭据 —— 此后 net_is_paired() 为假，重启即落配对页；
 *   4. 重启 —— **保留 Wi-Fi**：用户换的只是「家庭」，不是「网络」，
 *      让他再输一次 Wi-Fi 密码是没必要的惩罚。
 */
static void run_unbind_local(void)
{
    __atomic_store_n(&s_unbind_requested, false, __ATOMIC_RELEASE);
    APP_LOGW(TAG, "unbind_begin", "device=%.8s", net_device_id());

    const app_err_t nerr = net_self_unbind();      /* best-effort，失败也继续 */
    const app_err_t perr = cache_purge_household();
    (void)app_state_set_current_asset("");         /* 屏上那张已经不存在了 */
    const app_err_t cerr = net_clear_credentials();

    APP_LOGW(TAG, "unbind_done", "net=%d purge=%d cred=%d", (int)nerr, (int)perr, (int)cerr);

    /* 给日志与 NVS 落盘留时间：重启前掉电最容易丢的就是刚 commit 的那几个 key，
     * 而这里恰好是「清了却还在」后果最重的一处 —— 第二个人还能拿旧凭据刷图 */
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

/** 低频轮播策略实例：只产决策，不产命令（命令链仍由 cmd_exec 独占）。 */
static slideshow_t s_slideshow;

/**
 * 在空闲拍里跑一次策略：手动操作 / 免打扰 / 操作中三分支，全部纯逻辑。
 *
 * @return true = 本拍到点，请调用方走**既有 browse 路径**换下一张。
 *
 * 为什么不在本函数里直接换图：手动翻页与自动轮播必须是**同一条**上屏路径
 * （同一个 pin/unpin 账本、同一个「屏上现在是哪一张」的副本 s_cur_asset）。
 * 各写一份迟早会出现「自动换的下一张」与「手滑的下一张」不是同一序列，
 * 用户滑到的和自动跳到的对不上，账本也会分叉。
 */
static bool slideshow_tick(bool user_action)
{
    const display_config_t *cfg = display_config_snapshot();
    uint8_t hour = 0U;
    const bool time_ok = app_core_local_hour(&hour);
    const bool quiet = time_ok && display_config_in_quiet(cfg, hour, 0U);

    app_state_t st;
    bool busy = true; /* 拿不到状态 = 不换图：宁可不转，也不在未知界面上乱切 */
    bool watching = false;
    if (app_state_get(&st) == APP_OK) {
        /* V1.9 Q5：配网覆盖页仍算「正在看照片」—— 轮播节拍不重置、不进 HOLD_BUSY。
         * 否则「救网」期间照片停在进入那一张，退出后用户看到的是旧画面。
         * 场景表在 app_state.h 单一真源，app_photo 不自己枚举 WIFI_*。 */
        watching = app_scene_watches_photo((app_scene_id_t)st.scene);
        busy = (st.scene == (uint8_t)SCENE_PAIR || st.scene == (uint8_t)SCENE_OTA ||
                st.scene == (uint8_t)SCENE_CONFIRM_UNBIND ||
                st.scene == (uint8_t)SCENE_LISTENING ||
                st.scene == (uint8_t)SCENE_VOICE_RECORDING);
    }
    /* 只有「正在看照片」才轮播：思考中 / 没找到 / 配网引导 / 故障提示这些界面上
     * 自动换图会把用户正在读的信息直接冲掉。 */
    if (!watching) {
        busy = true;
    }

    const slideshow_action_t act = slideshow_update(&s_slideshow, app_core_uptime_ms(),
                                                     user_action, quiet, busy);
    if (act == SLIDESHOW_ADVANCE) {
        APP_LOGI(TAG, "slideshow", "tick=advance interval=%u", (unsigned)s_slideshow.interval_ms);
        return true;
    }
    return false;
}

static void photo_task(void *arg)
{
    (void)arg;
    slideshow_init(&s_slideshow,
                   display_config_snapshot()->slideshow.interval_ms);

    for (;;) {
        /* 解绑优先于一切：它是一次**不可撤销**的用户动作，屏幕上已经写着
         * 「正在解除绑定」。此时还在跑 pending / 下载 只会让用户多等几秒，
         * 甚至在下到一半时把文件写进即将被清掉的缓存里。 */
        if (__atomic_load_n(&s_unbind_requested, __ATOMIC_ACQUIRE)) {
            run_unbind_local();
            /* run_unbind_local() 末尾会重启，走不到这里 */
        }

        uint32_t render_revision = 0U;
        bool render_success = false;
        taskENTER_CRITICAL(&s_render_result_lock);
        if (s_render_result_pending) {
            render_revision = s_render_result_revision;
            render_success = s_render_result_success;
            s_render_result_pending = false;
        }
        taskEXIT_CRITICAL(&s_render_result_lock);
        if (render_revision != 0U) {
            cmd_exec_render_result(&s_exec, app_core_uptime_ms(), render_revision, render_success);
            __atomic_store_n(&s_expected_render_revision, 0U, __ATOMIC_RELEASE);
        }

        uint32_t sleep_ms = CE_POLL_INTERVAL_MS;
        const ce_action_t act = cmd_exec_next(&s_exec, app_core_uptime_ms(), &sleep_ms);

        if (act == CE_ACT_WAIT_RENDER) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(sleep_ms));
            continue;
        }

        if (act == CE_ACT_WAIT) {
            /* 新一轮检索先落地：它会让上一轮的点选失去意义（候选表已被替换）。
             * 放在点选之前处理，避免「点了旧一轮的第 3 格」正好撞上换轮。 */
            (void)pf_apply_inbox();

            /* 浏览缓存（观看态左右滑）先于命令与点选处理：它是**纯本地**操作
             * （对象必定已缓存），让一次翻页排在一条 HTTP 命令后面没有道理。
             * 先取浏览、后取点选，两者同时挂起时都不会丢：点选那条留到下一拍。 */
            const int16_t browse = __atomic_exchange_n(&s_pending_browse, -1, __ATOMIC_ACQ_REL);
            if (browse >= 0) {
                /* 用户手动翻页：重置轮播节拍，否则下一拍低优先级轮播会把
                 * 刚翻到的这张覆盖掉 */
                (void)slideshow_tick(true);
                run_browse((uint8_t)browse);
                continue;
            }

            /* 只在空闲时处理点选：命令执行机是单条状态机，中途插进来会把
             * 「下到一半的 Range 起点」和 ack 时序搅乱。可接受的原因是
             * 用户点选最多等当前这一步命令做完（一步 = 一次 HTTP/落盘）。 */
            const int16_t sel = __atomic_exchange_n(&s_pending_select, -1, __ATOMIC_ACQ_REL);
            /* 手动点选先喂给轮播策略：它要重置节拍，用户刚点的画面不能被下一拍覆盖 */
            const bool advance = slideshow_tick(sel >= 0);
            if (sel >= 0) {
                run_select((uint8_t)sel);
                continue;
            }
            /* 自动轮播到点：与手动翻页共用 run_browse，只取本地缓存里的下一张，
             * 不产生命令、不 ack、不联网（断网时照样轮播，这正是 G07 判据之一）。 */
            if (advance) {
                run_browse(APP_BROWSE_DIR_NEXT);
                continue;
            }
            /* 一轮检索的收尾（先上屏、再补缩略图）。一次一件，做完回来看命令 */
            if (pf_step()) {
                continue;
            }
            /* 可被 app_task_notify() 提前打断：配对完成 / MQTT 通知 / 点选 / 检索都靠它 */
            /**
             * 空闲等待要同时满足两个节拍：命令轮询的退避 sleep 与轮播的到下张剩余时间。
             *
             * 只用 sleep_ms 会漏掉后半个：断网时轮询退回长 sleep（真机实测 30s 档被拉到
             * 55s 才换一张），而轮播本该保持准点。所以取两者较小值 —— 只提前醒，不多等。
             */
            const uint32_t adv_ms = slideshow_ms_to_next(&s_slideshow, app_core_uptime_ms());
            uint32_t wait_ms = sleep_ms;
            if (adv_ms > 0U && adv_ms < wait_ms) {
                wait_ms = adv_ms;
            }
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
            continue;
        }

        const ce_result_t r = run_action(act);
        /**
         * 每一步的失败都必须留痕。缺这条日志时，命令链卡在中间表现为
         * 「poll 每 3s 说 accepted 一次、屏幕上什么都不变」—— 端口里各分支
         * 只是 return 一个枚举，没有任何一处打日志，故障就彻底不可见了。
         */
        if (r != CE_OK && r != CE_EMPTY) {
            APP_LOGW(TAG, "step_fail", "act=%s r=%d asset=%.8s",
                     act_name(act), (int)r, s_exec.job.asset_id);
        }
        /* 用调用后的时间戳：一步 HTTP 可能耗掉 8s，超时兜底必须看到这个时间 */
        cmd_exec_result(&s_exec, app_core_uptime_ms(), r);
    }
}

/* 两个「立刻拉一次」的来源：配对完成（day 0）、加速器通知（M2 起） */
static void on_event(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL) {
        return;
    }
    if (ev->id == EV_PHOTO_RENDER_RESULT) {
        if (ev->len < 5U) {
            APP_LOGW(TAG, "render_result_invalid", "len=%u", (unsigned)ev->len);
            return;
        }
        uint32_t revision = 0U;
        memcpy(&revision, ev->p.raw, sizeof(revision));
        if (revision == 0U ||
            revision != __atomic_load_n(&s_expected_render_revision, __ATOMIC_ACQUIRE)) {
            return;
        }
        taskENTER_CRITICAL(&s_render_result_lock);
        s_render_result_revision = revision;
        s_render_result_success = ev->p.raw[4] != 0U;
        s_render_result_pending = true;
        taskEXIT_CRITICAL(&s_render_result_lock);
        (void)app_task_notify(APP_TASK_PHOTO);
        return;
    }
    if (ev->id == EV_DISPLAY_CONFIG) {
        /* 云端改了轮播间隔：只更新策略实例，不产生命令、不打断当前命令链 */
        slideshow_init(&s_slideshow, display_config_snapshot()->slideshow.interval_ms);
        (void)app_task_notify(APP_TASK_PHOTO);
        return;
    }
    if (ev->id != EV_PAIR_BOUND && ev->id != EV_CMD_NUDGE) {
        return;
    }
    APP_LOGI(TAG, "kick", "reason=%s", (ev->id == EV_PAIR_BOUND) ? "paired" : "nudge");
    cmd_exec_kick(&s_exec);
    (void)app_task_notify(APP_TASK_PHOTO);
}

/**
 * 解绑确认。第二个订阅者（第一个是 ui_model，它只管屏幕）：
 * 「屏幕说什么」与「设备做什么」分属两个域，让 ui_model 去调网络会把
 * 「事件 → 语义」变成「事件 → 动作」，那条边界一旦破，渲染层就会开始联网。
 */
static void on_unbind(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_UI_UNBIND_CHOICE) {
        return;
    }
    if (ev->len == 0 || ev->p.raw[0] == 0) {
        return; /* 取消：设备侧什么都不用做，ui_model 自己会退回上一页 */
    }
    __atomic_store_n(&s_unbind_requested, true, __ATOMIC_RELEASE);
    (void)app_task_notify(APP_TASK_PHOTO);
}

/* -------------------------------------------------------------------- 对外 */

app_err_t photo_init(void)
{
    /* 索引的生命周期属于 app_storage：storage_mount() 已经按 SD 上的 mtime 重建过一次，
     * 这里再 reset 一次等于把「重启后不重下」直接抹掉，而且 pin 也会全部失效 */
    cmd_gate_reset();
    memset(s_cur_asset, 0, sizeof(s_cur_asset));

    s_ports = (cmd_exec_ports_t){
        .user = NULL,
        .poll = port_poll,
        .ticket = port_ticket,
        .download = port_download,
        .commit = port_commit,
        .show = port_show,
        .ack = port_ack,
        .cached = port_cached,
        .reserve = port_reserve,
        .purge = port_purge,
        .emit = port_emit,
    };
    cmd_exec_init(&s_exec, &s_ports);

    const app_err_t err = app_event_subscribe(EV_PAIR_BOUND, on_event, NULL);
    if (err != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "event=pair_bound err=%d", (int)err);
    }
    if (app_event_subscribe(EV_CMD_NUDGE, on_event, NULL) != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "event=cmd_nudge");
    }
    if (app_event_subscribe(EV_DISPLAY_CONFIG, on_event, NULL) != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "event=display_config");
    }
    if (app_event_subscribe(EV_PHOTO_RENDER_RESULT, on_event, NULL) != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "event=photo_render_result");
    }
    if (app_event_subscribe(EV_UI_SELECT, on_select, NULL) != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "event=ui_select");
    }
    /* 主界面左右滑浏览缓存照片。订阅者只有本域：索引与 current_asset 都在这里，
     * 让别的域也订阅一次，就会出现「两次上屏」抢同一块帧缓冲。 */
    if (app_event_subscribe(EV_PHOTO_BROWSE, on_browse, NULL) != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "event=photo_browse");
    }
    if (app_event_subscribe(EV_UI_UNBIND_CHOICE, on_unbind, NULL) != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "event=unbind_choice");
    }
    /* 检索一轮：START / NOT_FOUND / DEGRADED 也订阅 —— 它们都意味着
     * 「上一轮的候选作废」，不订阅就会继续为一批已经不存在的候选下缩略图 */
    static const app_event_id_t search_evs[] = {
        EV_SEARCH_RESULT, EV_SEARCH_START, EV_SEARCH_NOT_FOUND, EV_SEARCH_DEGRADED,
    };
    for (size_t i = 0; i < sizeof(search_evs) / sizeof(search_evs[0]); i++) {
        if (app_event_subscribe(search_evs[i], on_search, NULL) != APP_OK) {
            APP_LOGW(TAG, "subscribe_fail", "event=%d", (int)search_evs[i]);
        }
    }

    if (app_task_create(APP_TASK_PHOTO, photo_task, NULL) != APP_OK) {
        APP_LOGE(TAG, "task_fail", "stage=create");
        return APP_ERR_NO_MEM;
    }

    APP_LOGI(TAG, "started", "poll_ms=%u reserve=%u", (unsigned)CE_POLL_INTERVAL_MS,
             (unsigned)CE_RESERVE_BYTES);
    return APP_OK;
}

app_err_t photo_show(const char *asset_id)
{
    if (asset_id == NULL || asset_id[0] == '\0') {
        return APP_ERR_INVALID_ARG;
    }
    /* 只负责「展示已在缓存里的这张」；取图链路一律走命令执行机，
     * 避免出现第二条「先下载再上屏」的实现（两条实现迟早不一致）。 */
    if (cache_index_find(asset_id) < 0) {
        APP_LOGW(TAG, "show_not_cached", "asset=%s", asset_id);
        return APP_ERR_NOT_CACHED;
    }
    uint32_t revision = 0U;
    if (port_show(NULL, asset_id, &revision) != CE_OK) {
        return APP_ERR_INVALID_STATE;
    }
    port_emit(NULL, CE_SIG_PHOTO_READY);
    return APP_OK;
}

app_err_t photo_restore_last(void)
{
    char id[CE_ASSET_ID_MAX];
    size_t len = sizeof(id);

    nvs_handle_t h;
    if (nvs_open(PHOTO_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return APP_ERR_NOT_FOUND; /* 从没上过图：调用方回 IDLE，正常 */
    }
    esp_err_t err = nvs_get_str(h, PHOTO_NVS_KEY_LAST, id, &len);
    nvs_close(h);
    if (err != ESP_OK || id[0] == '\0' || !cfs_id_valid(id)) {
        /* NVS 是不可信输入：uuid 不合法直接放弃，绝不拿它去拼路径。
         * 损坏的 key 就地清掉，免得每次开机都读一遍坏值。 */
        if (err == ESP_OK) {
            last_asset_clear();
        }
        return APP_ERR_NOT_FOUND;
    }

    /* 串户与换卡防线：只有「缓存里确实有这张 L1」才恢复。
     * 换户已清 key + cache_purge，双保险；缓存被淘汰掉也不该开机画一个加载态空屏。 */
    bool have = false;
    const app_err_t herr = cache_has(id, APP_CACHE_LAYER_L1, &have);
    if (herr != APP_OK || !have) {
        APP_LOGI(TAG, "restore_skip", "asset=%.8s reason=not_cached err=%d", id, (int)herr);
        return APP_ERR_NOT_FOUND;
    }

    const app_err_t serr = photo_show(id);
    if (serr == APP_OK) {
        APP_LOGI(TAG, "restored", "asset=%.8s", id);
    }
    return serr;
}

app_err_t photo_prefetch(const char *const asset_ids[], size_t n)
{
    (void)asset_ids;
    (void)n;
    /* 预取现在是**域内**的事：EV_SEARCH_RESULT 到达时由本文件决定「先上屏第一张、
     * 再补候选的 L2」。外部再开一个「请预取这几张」的入口，等于允许第三方
     * 往缓存里塞一批不受一轮检索约束的资产，而那些 L2 没有索引、没人负责清。
     * 所以这里保持不支持 —— 不是没做，是刻意不开放。 */
    return APP_ERR_NOT_SUPPORTED;
}

app_err_t photo_decode_to_buf(const uint8_t *jpeg, size_t len,
                              uint16_t **out_rgb565, uint16_t *out_w, uint16_t *out_h)
{
    (void)jpeg;
    (void)len;
    (void)out_rgb565;
    (void)out_w;
    (void)out_h;
    /* 解码归显示通路（技术方案 §4.4：硬件 JPEG 解码器 → PSRAM 帧缓冲 → LVGL），
     * 与 RGB 面板双缓冲一起落地；本域只保证「文件在 SD 上、尺寸是 800×480」。 */
    return APP_ERR_NOT_SUPPORTED;
}
