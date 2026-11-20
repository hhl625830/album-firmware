/**
 * app_pair_text.c — 配对文案表
 *
 * 优先级：终态 > 在途 > 冷却 > 错误原因 > 默认。
 * 用户此刻最需要知道的是"发生了什么、我该做什么"：
 *   - 已绑定 / 正在配对 / 被锁：这三个状态本身比上一次的错误更重要；
 *   - 其余情况把上一次的结果说清楚（配对码不对 vs 网络不通，用户动作完全不同）。
 */
#include "app_pair_text.h"

const char *app_pair_text(app_pair_view_state_t st, app_pair_view_result_t rs)
{
    if (st == APP_PAIR_ST_BOUND) {
        return "配对成功";
    }
    if (st == APP_PAIR_ST_CLAIMING) {
        return "正在配对…";
    }
    if (st == APP_PAIR_ST_LOCKED) {
        /* 限流与猜错都会进冷却，但原因不同，说法要分开 */
        if (rs == APP_PAIR_RS_RATE_LIMITED) {
            return "操作太频繁，请稍后再试";
        }
        return "尝试次数过多，请稍后再试";
    }

    switch (rs) {
    case APP_PAIR_RS_CODE_NOT_FOUND:
        return "配对码不对，请重新输入";
    case APP_PAIR_RS_CODE_USED:
        return "这个码已被其他设备用过，请重新生成";
    case APP_PAIR_RS_CODE_EXPIRED:
        return "配对码已过期，请重新生成";
    case APP_PAIR_RS_NET:
        return "网络不通，请重试";
    case APP_PAIR_RS_MALFORMED:
        return "服务异常，请稍后再试";
    default:
        break;
    }

    if (st == APP_PAIR_ST_TYPING) {
        return "请输入 6 位配对码";
    }
    if (st == APP_PAIR_ST_READY) {
        return "正在提交…";
    }
    return "请输入配对码";
}
