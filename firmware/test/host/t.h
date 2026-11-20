/**
 * t.h — host 单测极简断言（firmware/test/host）
 *
 * 不引第三方框架：这些测试要在没有网络的 CI 和任何一台开发机上都能 `cc` 直接跑。
 * 依赖 ASan/UBSan（run.sh 默认开）来做越界与未定义行为兜底 —— 断言只覆盖语义，
 * 内存安全交给 sanitizer，两者不重叠。
 */
#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int t_pass;
static int t_fail;
static const char *t_suite = "?";

static inline void t_begin(const char *suite)
{
    t_suite = suite;
    printf("== %s\n", suite);
}

static inline void t_ok(int cond, const char *name, const char *extra)
{
    if (cond) {
        t_pass++;
    } else {
        t_fail++;
        printf("  FAIL %s%s%s\n", name, extra ? "  → " : "", extra ? extra : "");
    }
}

/* 两参数形态：C 没有默认实参，用宏兜一个不带 extra 的版本 */
#define t_true(cond, name) t_ok((cond), (name), NULL)

static inline void t_eq_int(long got, long want, const char *name)
{
    char buf[160];
    if (got == want) {
        t_pass++;
        return;
    }
    t_fail++;
    snprintf(buf, sizeof(buf), "got=%ld want=%ld", got, want);
    t_ok(0, name, buf);
}

static inline void t_eq_str(const char *got, const char *want, const char *name)
{
    char buf[256];
    if (got != NULL && want != NULL && strcmp(got, want) == 0) {
        t_pass++;
        return;
    }
    t_fail++;
    snprintf(buf, sizeof(buf), "got=%s want=%s", got ? got : "(null)", want ? want : "(null)");
    t_ok(0, name, buf);
}

static inline int t_summary(void)
{
    printf("%s  pass=%d fail=%d\n", t_fail == 0 ? "PASS" : "FAILED", t_pass, t_fail);
    return t_fail == 0 ? 0 : 1;
}
