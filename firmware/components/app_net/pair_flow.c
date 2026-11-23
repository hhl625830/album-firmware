/**
 * pair_flow.c — 配对流程状态机（纯逻辑）
 *
 * 时间比较一律用无符号差值或 (int32_t) 差值：uint32 毫秒时基 49.7 天回绕，
 * 直接写 `now > deadline` 会在第 50 天把所有锁定当成"已到期"或"永不到期"。
 */
#include "pair_flow.h"

#include <stddef.h>
#include <string.h>

#include "app_json.h"
#include "app_pair_text.h"

/* 与 app_pair_text.h 的视图枚举逐项绑定：数值一旦错位，屏幕会说出与状态机相反的话 */
_Static_assert((int)PAIR_STATE_IDLE == (int)APP_PAIR_ST_IDLE, "pair_state 与视图枚举错位");
_Static_assert((int)PAIR_STATE_TYPING == (int)APP_PAIR_ST_TYPING, "pair_state 与视图枚举错位");
_Static_assert((int)PAIR_STATE_READY == (int)APP_PAIR_ST_READY, "pair_state 与视图枚举错位");
_Static_assert((int)PAIR_STATE_CLAIMING == (int)APP_PAIR_ST_CLAIMING, "pair_state 与视图枚举错位");
_Static_assert((int)PAIR_STATE_BOUND == (int)APP_PAIR_ST_BOUND, "pair_state 与视图枚举错位");
_Static_assert((int)PAIR_STATE_LOCKED == (int)APP_PAIR_ST_LOCKED, "pair_state 与视图枚举错位");
_Static_assert((int)PAIR_RESULT_OK == (int)APP_PAIR_RS_OK, "pair_result 与视图枚举错位");
_Static_assert((int)PAIR_RESULT_CODE_NOT_FOUND == (int)APP_PAIR_RS_CODE_NOT_FOUND, "pair_result 与视图枚举错位");
_Static_assert((int)PAIR_RESULT_CODE_USED == (int)APP_PAIR_RS_CODE_USED, "pair_result 与视图枚举错位");
_Static_assert((int)PAIR_RESULT_CODE_EXPIRED == (int)APP_PAIR_RS_CODE_EXPIRED, "pair_result 与视图枚举错位");
_Static_assert((int)PAIR_RESULT_RATE_LIMITED == (int)APP_PAIR_RS_RATE_LIMITED, "pair_result 与视图枚举错位");
_Static_assert((int)PAIR_RESULT_NET == (int)APP_PAIR_RS_NET, "pair_result 与视图枚举错位");
_Static_assert((int)PAIR_RESULT_MALFORMED == (int)APP_PAIR_RS_MALFORMED, "pair_result 与视图枚举错位");

static bool due(uint32_t now, uint32_t deadline)
{
    /* (int32_t) 差值 < 0 表示 now 还在 deadline 之前；差值语义在回绕处依然成立 */
    return (int32_t)(now - deadline) >= 0;
}

static bool is_digit(char ch)
{
    return ch >= '0' && ch <= '9';
}

static void drop_input(pair_flow_t *f)
{
    f->len = 0;
    memset(f->code, 0, sizeof(f->code));
}

/* 输满 → READY，未满 → TYPING/IDLE；用于从 CLAIMING / 异常态回到"可编辑" */
static void settle_input_state(pair_flow_t *f)
{
    if (f->len == 0) {
        f->state = PAIR_STATE_IDLE;
    } else if (f->len >= PAIR_CODE_LEN) {
        f->state = PAIR_STATE_READY;
    } else {
        f->state = PAIR_STATE_TYPING;
    }
}

/* 锁定到期即解锁。必须由每个入口调用：否则 tick 没被调度时用户按什么都没反应 */
static void unlock_if_due(pair_flow_t *f, uint32_t now_ms)
{
    if (f->state != PAIR_STATE_LOCKED) {
        return;
    }
    if (!due(now_ms, f->lock_until_ms)) {
        return;
    }
    f->lock_until_ms = 0;
    f->fails = 0;
    f->last_result = PAIR_RESULT_OK;
    settle_input_state(f);
}

void pair_flow_init(pair_flow_t *f)
{
    if (f == NULL) {
        return;
    }
    memset(f, 0, sizeof(*f));
    f->state = PAIR_STATE_IDLE;
}

bool pair_flow_digit(pair_flow_t *f, char ch, uint32_t now_ms)
{
    if (f == NULL || !is_digit(ch)) {
        return false;
    }
    unlock_if_due(f, now_ms);

    /* 在途时不允许改输入：发出去的是哪 6 位，回来的结果就必须对应哪 6 位 */
    if (f->state == PAIR_STATE_CLAIMING || f->state == PAIR_STATE_BOUND) {
        return false;
    }
    if (f->state == PAIR_STATE_LOCKED) {
        return false;
    }
    if (f->len >= PAIR_CODE_LEN) {
        return false; /* 满了不覆盖：第 7 次按键不该悄悄改掉第 1 位 */
    }

    f->code[f->len] = ch;
    f->len++;
    f->code[f->len] = '\0';
    f->last_input_ms = now_ms;
    f->last_result = PAIR_RESULT_OK; /* 用户在改，旧的错误提示该消失了 */

    settle_input_state(f);
    return f->state == PAIR_STATE_READY;
}

bool pair_flow_backspace(pair_flow_t *f, uint32_t now_ms)
{
    if (f == NULL) {
        return false;
    }
    unlock_if_due(f, now_ms);
    if (f->state == PAIR_STATE_CLAIMING || f->state == PAIR_STATE_BOUND ||
        f->state == PAIR_STATE_LOCKED) {
        return false;
    }
    if (f->len == 0) {
        return false;
    }
    f->len--;
    f->code[f->len] = '\0';
    f->last_input_ms = now_ms;
    f->last_result = PAIR_RESULT_OK;
    settle_input_state(f);
    return true;
}

void pair_flow_clear(pair_flow_t *f)
{
    if (f == NULL) {
        return;
    }
    if (f->state == PAIR_STATE_CLAIMING || f->state == PAIR_STATE_BOUND ||
        f->state == PAIR_STATE_LOCKED) {
        return;
    }
    drop_input(f);
    settle_input_state(f);
}

bool pair_flow_set_code(pair_flow_t *f, const char *code, uint32_t now_ms)
{
    if (f == NULL || code == NULL) {
        return false;
    }
    for (size_t i = 0; i < PAIR_CODE_LEN; i++) {
        if (!is_digit(code[i])) {
            return false; /* 非数字整串拒绝：与 digit 同一口径，不做静默修正 */
        }
    }
    if (code[PAIR_CODE_LEN] != '\0') {
        return false; /* 长度必须**正好** 6 位：多一位就是上游拼错了 */
    }

    unlock_if_due(f, now_ms);
    if (f->state == PAIR_STATE_CLAIMING || f->state == PAIR_STATE_BOUND ||
        f->state == PAIR_STATE_LOCKED) {
        return false;
    }

    memcpy(f->code, code, PAIR_CODE_LEN);
    f->code[PAIR_CODE_LEN] = '\0';
    f->len = (uint8_t)PAIR_CODE_LEN;
    f->last_input_ms = now_ms;
    f->last_result = PAIR_RESULT_OK;
    f->state = PAIR_STATE_READY;
    return true;
}

const char *pair_flow_code(const pair_flow_t *f)
{
    if (f == NULL || f->len < PAIR_CODE_LEN) {
        return NULL;
    }
    return f->code;
}

pair_submit_t pair_flow_can_submit(const pair_flow_t *f, uint32_t now_ms, uint32_t *out_wait_ms)
{
    if (out_wait_ms != NULL) {
        *out_wait_ms = 0;
    }
    if (f == NULL) {
        return PAIR_SUBMIT_INCOMPLETE;
    }

    if (f->state == PAIR_STATE_BOUND) {
        return PAIR_SUBMIT_BOUND;
    }
    if (f->state == PAIR_STATE_LOCKED && !due(now_ms, f->lock_until_ms)) {
        if (out_wait_ms != NULL) {
            *out_wait_ms = f->lock_until_ms - now_ms;
        }
        return PAIR_SUBMIT_LOCKED;
    }
    if (f->state == PAIR_STATE_CLAIMING) {
        /* 超时后允许重发；在途期间一律拒绝，避免两条 claim 同时消费同一个码 */
        const uint32_t elapsed = now_ms - f->claiming_ms;
        if (elapsed < PAIR_CLAIM_TIMEOUT_MS) {
            if (out_wait_ms != NULL) {
                *out_wait_ms = PAIR_CLAIM_TIMEOUT_MS - elapsed;
            }
            return PAIR_SUBMIT_BUSY;
        }
    }
    if (f->len < PAIR_CODE_LEN) {
        return PAIR_SUBMIT_INCOMPLETE;
    }
    return PAIR_SUBMIT_OK;
}

void pair_flow_mark_claiming(pair_flow_t *f, uint32_t now_ms)
{
    if (f == NULL) {
        return;
    }
    f->state = PAIR_STATE_CLAIMING;
    f->claiming_ms = now_ms;
}

void pair_flow_on_result(pair_flow_t *f, pair_result_t r, uint32_t now_ms)
{
    if (f == NULL) {
        return;
    }
    f->last_result = (uint8_t)r;

    switch (r) {
    case PAIR_RESULT_OK:
        drop_input(f);
        f->fails = 0;
        f->lock_until_ms = 0;
        f->state = PAIR_STATE_BOUND;
        break;

    case PAIR_RESULT_CODE_NOT_FOUND:
    case PAIR_RESULT_CODE_USED:
    case PAIR_RESULT_CODE_EXPIRED:
        /* 码本身已经无效：留着它只会让用户再按一次、再失败一次 */
        drop_input(f);
        f->fails++;
        if (f->fails >= PAIR_FAILS_TO_LOCK) {
            f->state = PAIR_STATE_LOCKED;
            f->lock_until_ms = now_ms + PAIR_LOCK_MS;
        } else {
            settle_input_state(f);
        }
        break;

    case PAIR_RESULT_RATE_LIMITED:
        /* 服务端限流：码可能还有效，保留输入；等一会儿直接重试 */
        f->state = PAIR_STATE_LOCKED;
        f->lock_until_ms = now_ms + PAIR_LOCK_MS;
        break;

    case PAIR_RESULT_NET:
        /* 网络失败：输入原样保留，fails 不增 —— 网差不该让人被锁 */
        settle_input_state(f);
        break;

    case PAIR_RESULT_MALFORMED:
    default:
        /* 服务端 200 却缺 device_secret：重试也是同一份坏响应，回空态 */
        drop_input(f);
        settle_input_state(f);
        break;
    }
}

bool pair_flow_tick(pair_flow_t *f, uint32_t now_ms)
{
    if (f == NULL) {
        return false;
    }

    if (f->state == PAIR_STATE_LOCKED) {
        if (!due(now_ms, f->lock_until_ms)) {
            return false;
        }
        unlock_if_due(f, now_ms);
        return true;
    }

    if (f->state == PAIR_STATE_CLAIMING) {
        /* 在途超时按网络失败处理：不然后台请求丢了，屏幕会永远停在"正在配对" */
        if ((now_ms - f->claiming_ms) < PAIR_CLAIM_TIMEOUT_MS) {
            return false;
        }
        f->last_result = PAIR_RESULT_NET;
        settle_input_state(f);
        return true;
    }

    if (f->len > 0 && (f->state == PAIR_STATE_TYPING || f->state == PAIR_STATE_READY)) {
        if ((now_ms - f->last_input_ms) >= PAIR_IDLE_CLEAR_MS) {
            drop_input(f);
            f->last_result = PAIR_RESULT_OK;
            settle_input_state(f);
            return true;
        }
    }

    return false;
}

/* 文案表在 app_core：ui_model 也要用，而渲染层不允许依赖本组件 */
const char *pair_flow_hint(const pair_flow_t *f)
{
    if (f == NULL) {
        return "";
    }
    return app_pair_text((app_pair_view_state_t)f->state, (app_pair_view_result_t)f->last_result);
}

bool pair_flow_can_edit(const pair_flow_t *f, uint32_t now_ms)
{
    if (f == NULL) {
        return false;
    }
    if (f->state == PAIR_STATE_BOUND) {
        return false;
    }
    if (f->state == PAIR_STATE_LOCKED && !due(now_ms, f->lock_until_ms)) {
        return false;
    }
    return f->state != PAIR_STATE_CLAIMING;
}

uint8_t pair_flow_entered(const pair_flow_t *f)
{
    return (f != NULL) ? f->len : 0;
}

pair_result_t pair_parse_claim(int status, const char *json, size_t len,
                               char *out_device_id, size_t id_cap,
                               char *out_secret, size_t secret_cap)
{
    if (out_device_id != NULL && id_cap > 0) {
        out_device_id[0] = '\0';
    }
    if (out_secret != NULL && secret_cap > 0) {
        out_secret[0] = '\0';
    }

    if (status < 0) {
        return PAIR_RESULT_NET; /* 传输层没拿到响应：与"服务端拒绝"必须区分开 */
    }

    if (status == 200) {
        if (json == NULL || out_device_id == NULL || out_secret == NULL) {
            return PAIR_RESULT_MALFORMED;
        }
        if (app_json_get_str(json, len, "device_id", out_device_id, id_cap, NULL) != APP_OK ||
            app_json_get_str(json, len, "device_secret", out_secret, secret_cap, NULL) != APP_OK) {
            return PAIR_RESULT_MALFORMED;
        }
        if (out_device_id[0] == '\0' || out_secret[0] == '\0') {
            return PAIR_RESULT_MALFORMED;
        }
        return PAIR_RESULT_OK;
    }

    if (status == 404) {
        return PAIR_RESULT_CODE_NOT_FOUND;
    }
    if (status == 409) {
        char code[40];
        if (json != NULL &&
            app_json_get_str(json, len, "code", code, sizeof(code), NULL) == APP_OK &&
            strcmp(code, "CLAIM_CODE_EXPIRED") == 0) {
            return PAIR_RESULT_CODE_EXPIRED;
        }
        /* 409 只可能是「已用」或「过期」；解析不出来按「已用」处理 ——
         * 两者对用户的下一步都是「回手机重新生成一个码」，不必死抠分类 */
        return PAIR_RESULT_CODE_USED;
    }
    if (status == 429) {
        return PAIR_RESULT_RATE_LIMITED;
    }
    if (status >= 500) {
        return PAIR_RESULT_NET; /* 5xx 是服务端临时故障，重试是有意义的 */
    }
    return PAIR_RESULT_MALFORMED;
}
