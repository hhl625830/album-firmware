/**
 * t_als_policy.c — TSL2591 照度换算的 host 单测
 *
 * 为什么必须 host 测：增益/积分时间换算错了，真机上只会表现为「灯一暗就熄屏」
 * 或「白天一直不亮」，没有崩溃、没有日志，靠肉眼最难定位。这里用假计数穷举。
 */
#include "t.h"

#include "als_policy.h"

static void test_config_mapping(void)
{
    t_begin("als_policy / 配置映射");

    t_eq_int(100, als_policy_atime_ms(ALS_ATIME_100MS), "100ms 码");
    t_eq_int(600, als_policy_atime_ms(ALS_ATIME_600MS), "600ms 码");
    t_eq_int(0, als_policy_atime_ms((als_atime_t)6), "非法积分码 → 0");

    t_eq_int(1, als_policy_gain_mult(ALS_GAIN_LOW), "LOW = 1x");
    t_eq_int(25, als_policy_gain_mult(ALS_GAIN_MED), "MED = 25x");
    t_eq_int(428, als_policy_gain_mult(ALS_GAIN_HIGH), "HIGH = 428x");
    t_eq_int(9876, als_policy_gain_mult(ALS_GAIN_MAX), "MAX = 9876x");
    t_eq_int(0, als_policy_gain_mult((als_gain_t)0x99), "非法增益码 → 0");
}

static void test_saturation_and_zero(void)
{
    t_begin("als_policy / 饱和与全黑");

    t_true(als_policy_saturated(0xFFFF, 0), "ch0 满量程 → 饱和");
    t_true(als_policy_saturated(0, 0xFFFF), "ch1 满量程 → 饱和");
    t_true(!als_policy_saturated(1000, 900), "正常读数不饱和");

    t_true(als_policy_lux(0xFFFF, 0, ALS_GAIN_MED, ALS_ATIME_200MS) == 0.0f,
           "饱和读数 → 0 lux");
    t_true(als_policy_lux(0, 0, ALS_GAIN_MED, ALS_ATIME_200MS) == 0.0f,
           "全黑 → 0 lux");
    t_true(als_policy_lux(1000, 0, (als_gain_t)0x99, ALS_ATIME_200MS) == 0.0f,
           "非法增益 → 0 lux");
}

static void test_monotonic_and_ir(void)
{
    t_begin("als_policy / 单调性与 IR 剔除");

    const float dark = als_policy_lux(1000, 0, ALS_GAIN_LOW, ALS_ATIME_100MS);
    const float bright = als_policy_lux(2000, 0, ALS_GAIN_LOW, ALS_ATIME_100MS);
    t_true(bright > dark, "ch0 翻倍 → lux 变大");

    const float ir_heavy = als_policy_lux(1000, 900, ALS_GAIN_LOW, ALS_ATIME_100MS);
    t_true(ir_heavy < dark, "IR 占比高 → lux 变小");
    t_true(ir_heavy >= 0.0f, "IR 剔除不得产生负照度");
}

static void test_gain_and_atime_scaling(void)
{
    t_begin("als_policy / 增益与积分时间缩放");

    const float low = als_policy_lux(1000, 0, ALS_GAIN_LOW, ALS_ATIME_100MS);
    const float med = als_policy_lux(1000, 0, ALS_GAIN_MED, ALS_ATIME_100MS);
    const float long_it = als_policy_lux(1000, 0, ALS_GAIN_LOW, ALS_ATIME_600MS);

    t_true(med < low, "同一计数下高增益对应更低照度");
    t_true(long_it < low, "同一计数下长积分对应更低照度");
}

static void test_typical_indoor(void)
{
    t_begin("als_policy / 室内典型值");

    /* MED(25x) + 200ms：cpl = 200*25/408 ≈ 12.25 counts/lux；1225 counts ≈ 100 lux */
    const float lux = als_policy_lux(1225, 0, ALS_GAIN_MED, ALS_ATIME_200MS);
    t_true(lux > 90.0f && lux < 110.0f, "默认配置下 1225 counts ≈ 100 lux");
}

int main(void)
{
    test_config_mapping();
    test_saturation_and_zero();
    test_monotonic_and_ir();
    test_gain_and_atime_scaling();
    test_typical_indoor();
    return t_summary();
}
