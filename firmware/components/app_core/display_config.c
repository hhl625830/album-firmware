/**
 * display_config.c — 见 display_config.h。零分配、整份作废、RAM 快照。
 */
#include "display_config.h"

#include <stdio.h>
#include <string.h>

#include "app_json.h"

const char *const display_config_templates[] = {
    "recent_upload", "today_memory", "past_today",
    "favorite", "recent_received", "travel_memory",
};
const size_t display_config_template_count =
    sizeof(display_config_templates) / sizeof(display_config_templates[0]);

static display_config_t s_snapshot;

void display_config_default(display_config_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->quiet.start_hour = 22U;
    out->quiet.start_min = 0U;
    out->quiet.end_hour = 7U;
    out->quiet.end_min = 0U;
}

void display_config_reset_for_test(void)
{
    display_config_default(&s_snapshot);
}

const display_config_t *display_config_snapshot(void)
{
    if (!s_snapshot.valid) {
        /* 缺省值每次现算：避免静态初始化顺序与「谁改过快照」的歧义 */
        static display_config_t s_default;
        display_config_default(&s_default);
        return &s_default;
    }
    return &s_snapshot;
}

/** "HH:MM" → 时/分。非法（长度、字符、越界）返回 false。 */
static bool parse_hhmm(const char *buf, size_t len, uint8_t *hour, uint8_t *minute)
{
    if (buf == NULL || hour == NULL || minute == NULL || len != 5U) {
        return false;
    }
    const unsigned char *p = (const unsigned char *)buf;
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9' || p[2] != ':' ||
        p[3] < '0' || p[3] > '9' || p[4] < '0' || p[4] > '9') {
        return false;
    }
    const uint8_t h = (uint8_t)((p[0] - '0') * 10U + (p[1] - '0'));
    const uint8_t m = (uint8_t)((p[3] - '0') * 10U + (p[4] - '0'));
    if (h > 23U || m > 59U) {
        return false;
    }
    *hour = h;
    *minute = m;
    return true;
}

/** asset_id 白名单形状：uuid 36 字符，8-4-4-4-12，仅 hex 与 '-'。 */
static bool valid_asset_id(const char *s)
{
    if (s == NULL || strlen(s) != 36U) {
        return false;
    }
    for (size_t i = 0; i < 36U; i++) {
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (s[i] != '-') {
                return false;
            }
        } else {
            const char c = s[i];
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                             (c >= 'A' && c <= 'F');
            if (!hex) {
                return false;
            }
        }
    }
    return true;
}

static bool parse_quiet(const char *json, size_t len, display_quiet_t *q)
{
    char buf[DISPLAY_TIME_MAX];
    size_t got = 0;
    if (app_json_get_str(json, len, "display_config.quiet_hours.start", buf, sizeof(buf), &got) != APP_OK ||
        !parse_hhmm(buf, got, &q->start_hour, &q->start_min)) {
        return false;
    }
    got = 0;
    if (app_json_get_str(json, len, "display_config.quiet_hours.end", buf, sizeof(buf), &got) != APP_OK ||
        !parse_hhmm(buf, got, &q->end_hour, &q->end_min)) {
        return false;
    }
    return true;
}

static bool parse_interval(const char *json, size_t len, display_slideshow_t *s)
{
    uint64_t v = 0;
    if (app_json_get_u64(json, len, "display_config.slideshow.interval_ms", &v) != APP_OK) {
        return false;
    }
    if (v == 0U) {
        s->interval_ms = 0U; /* 云端未标定：设备用骨架常量，不在这里编造 */
    } else if (v < DISPLAY_INTERVAL_MIN_MS) {
        s->interval_ms = DISPLAY_INTERVAL_MIN_MS;
    } else if (v > DISPLAY_INTERVAL_MAX_MS) {
        s->interval_ms = DISPLAY_INTERVAL_MAX_MS;
    } else {
        s->interval_ms = (uint32_t)v;
    }
    return true;
}

static bool parse_album(const char *json, size_t len, display_album_t *a)
{
    size_t got = 0;
    if (app_json_get_str(json, len, "display_config.album.template_id",
                         a->template_id, sizeof(a->template_id), &got) != APP_OK) {
        return false;
    }
    bool known = false;
    for (size_t i = 0; i < display_config_template_count; i++) {
        if (strcmp(a->template_id, display_config_templates[i]) == 0) {
            known = true;
            break;
        }
    }
    if (!known) {
        return false;
    }

    size_t n = 0;
    if (app_json_array_len(json, len, "display_config.album.playlist", &n) != APP_OK ||
        n > DISPLAY_PLAYLIST_MAX) {
        return false; /* 超长整份作废，不截断（截断会静默改变云端排序语义） */
    }
    a->count = (uint8_t)n;
    for (size_t i = 0; i < n; i++) {
        char path[96];
        snprintf(path, sizeof(path), "display_config.album.playlist[%zu]", i);
        got = 0;
        if (app_json_get_str(json, len, path, a->playlist[i], DISPLAY_ASSET_ID_MAX, &got) != APP_OK ||
            !valid_asset_id(a->playlist[i])) {
            return false;
        }
    }
    return true;
}

/** portrait_pairs 可选：缺省 = 0 对；出现即必须全合法。 */
static bool parse_pairs(const char *json, size_t len, display_pairs_t *p)
{
    size_t n = 0;
    const app_err_t err = app_json_array_len(json, len, "display_config.portrait_pairs", &n);
    if (err == APP_ERR_NOT_FOUND) {
        p->count = 0U;
        return true;
    }
    if (err != APP_OK || n > DISPLAY_PAIR_MAX) {
        return false;
    }
    p->count = (uint8_t)n;
    for (size_t i = 0; i < n; i++) {
        char path[96];
        size_t two = 0;
        snprintf(path, sizeof(path), "display_config.portrait_pairs[%zu]", i);
        if (app_json_array_len(json, len, path, &two) != APP_OK || two != 2U) {
            return false; /* 只有一张 / 三张以上 → 非法整份作废，设备另走单张回退 */
        }
        for (size_t k = 0; k < 2U; k++) {
            char elem[112];
            size_t got = 0;
            snprintf(elem, sizeof(elem), "%s[%zu]", path, k);
            if (app_json_get_str(json, len, elem, p->pairs[i][k], DISPLAY_ASSET_ID_MAX,
                                 &got) != APP_OK || !valid_asset_id(p->pairs[i][k])) {
                return false;
            }
        }
    }
    return true;
}

app_err_t display_config_parse(const char *json, size_t len, display_config_t *out)
{
    if (json == NULL || len == 0U) {
        return APP_ERR_INVALID_ARG;
    }
    app_json_span_t root;
    const app_err_t found = app_json_find(json, len, "display_config", &root);
    if (found == APP_ERR_NOT_FOUND) {
        return APP_ERR_NOT_FOUND; /* 字段可选：没有就是没下发 */
    }
    if (found != APP_OK) {
        return APP_ERR_PARSE; /* 报文结构坏了，不能伪装成「字段缺失」 */
    }

    /* 只在本地临时块里组装；全部通过后才一次性发布 —— 这是「整份作废」的实现方式 */
    display_config_t t;
    display_config_default(&t);

    if (!parse_quiet(json, len, &t.quiet) ||
        !parse_interval(json, len, &t.slideshow) ||
        !parse_album(json, len, &t.album) ||
        !parse_pairs(json, len, &t.pairs)) {
        return APP_ERR_PARSE; /* 保留上一次有效快照（或缺省） */
    }
    t.valid = true;

    if (out != NULL) {
        *out = t;
    } else {
        s_snapshot = t;
    }
    return APP_OK;
}

/** 逐字段比较，不 memcmp 整块：结构体有 padding，未写到的字节不能算「变了」。 */
bool display_config_changed(const display_config_t *a, const display_config_t *b)
{
    if (a == b) {
        return false;
    }
    if (a == NULL || b == NULL) {
        return true;
    }
    if (a->valid != b->valid) {
        return true;
    }
    if (!a->valid) {
        /* 两份都还没成功解析过：等同缺省，没有可通知的内容 */
        return false;
    }
    if (a->quiet.start_hour != b->quiet.start_hour ||
        a->quiet.start_min != b->quiet.start_min ||
        a->quiet.end_hour != b->quiet.end_hour ||
        a->quiet.end_min != b->quiet.end_min) {
        return true;
    }
    if (a->slideshow.interval_ms != b->slideshow.interval_ms) {
        return true;
    }
    if (strcmp(a->album.template_id, b->album.template_id) != 0 ||
        a->album.count != b->album.count) {
        return true;
    }
    for (uint8_t i = 0; i < a->album.count; i++) {
        if (strcmp(a->album.playlist[i], b->album.playlist[i]) != 0) {
            return true;
        }
    }
    if (a->pairs.count != b->pairs.count) {
        return true;
    }
    for (uint8_t i = 0; i < a->pairs.count; i++) {
        if (strcmp(a->pairs.pairs[i][0], b->pairs.pairs[i][0]) != 0 ||
            strcmp(a->pairs.pairs[i][1], b->pairs.pairs[i][1]) != 0) {
            return true;
        }
    }
    return false;
}

bool display_config_in_quiet(const display_config_t *cfg, uint8_t hour, uint8_t minute){
    if (cfg == NULL || hour > 23U || minute > 59U) {
        return false;
    }
    const uint32_t now = (uint32_t)hour * 60U + minute;
    const uint32_t beg = (uint32_t)cfg->quiet.start_hour * 60U + cfg->quiet.start_min;
    const uint32_t end = (uint32_t)cfg->quiet.end_hour * 60U + cfg->quiet.end_min;
    if (beg == end) {
        return true; /* 全天免打扰 */
    }
    if (beg < end) {
        return now >= beg && now < end;
    }
    return now >= beg || now < end; /* 跨午夜，如 22:00-07:00 */
}

bool display_config_pair_for(const display_config_t *cfg, const char *asset_id,
                             char *other, size_t other_cap)
{
    if (cfg == NULL || asset_id == NULL || asset_id[0] == '\0') {
        return false;
    }
    for (uint8_t i = 0; i < cfg->pairs.count && i < DISPLAY_PAIR_MAX; i++) {
        for (uint8_t k = 0; k < 2U; k++) {
            if (strcmp(cfg->pairs.pairs[i][k], asset_id) == 0) {
                const char *peer = cfg->pairs.pairs[i][(k == 0U) ? 1U : 0U];
                if (peer[0] == '\0') {
                    return false; /* 只有一张：回退完整适配单张 */
                }
                if (other != NULL && other_cap > 0U) {
                    size_t n = 0;
                    while (n + 1U < other_cap && peer[n] != '\0') {
                        other[n] = peer[n];
                        n++;
                    }
                    other[n] = '\0';
                }
                return true;
            }
        }
    }
    return false;
}
