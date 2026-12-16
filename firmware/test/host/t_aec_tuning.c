/**
 * t_aec_tuning.c — AEC 档位解析与参数映射的 host 单测
 *
 * 真机没跑之前 filter_length / nlp_level 只能靠串口切档验证；如果「档位名→参数」
 * 这张表本身错了，现场会表现为「切了 strong 却没变」或「lite 反而更激进」，
 * 而且很难和 esp-sr 算法效果区分。这里把表穷举掉。
 */
#include "t.h"

#include "aec_tuning.h"

int main(void)
{
    t_begin("aec_tuning");

    t_eq_int((long)AEC_PROFILE_DEFAULT, 0, "默认档序号稳定（NVS 存的就是它）");
    t_eq_int((long)AEC_PROFILE_STRONG, 1, "强档序号稳定");
    t_eq_int((long)AEC_PROFILE_LITE, 2, "轻档序号稳定");

    t_eq_int((long)aec_profile_parse("default", AEC_PROFILE_COUNT), (long)AEC_PROFILE_DEFAULT,
             "解析 default");
    t_eq_int((long)aec_profile_parse("balanced", AEC_PROFILE_COUNT), (long)AEC_PROFILE_DEFAULT,
             "解析 balanced 别名");
    t_eq_int((long)aec_profile_parse("0", AEC_PROFILE_COUNT), (long)AEC_PROFILE_DEFAULT,
             "解析数字 0");
    t_eq_int((long)aec_profile_parse("strong", AEC_PROFILE_COUNT), (long)AEC_PROFILE_STRONG,
             "解析 strong");
    t_eq_int((long)aec_profile_parse("1", AEC_PROFILE_COUNT), (long)AEC_PROFILE_STRONG,
             "解析数字 1");
    t_eq_int((long)aec_profile_parse("lite", AEC_PROFILE_COUNT), (long)AEC_PROFILE_LITE,
             "解析 lite");
    t_eq_int((long)aec_profile_parse("2", AEC_PROFILE_COUNT), (long)AEC_PROFILE_LITE,
             "解析数字 2");

    t_eq_int((long)aec_profile_parse("STRONG", AEC_PROFILE_LITE), (long)AEC_PROFILE_LITE,
             "大小写不匹配时回 fallback");
    t_eq_int((long)aec_profile_parse("bogus", AEC_PROFILE_DEFAULT), (long)AEC_PROFILE_DEFAULT,
             "未知名字回 fallback");
    t_eq_int((long)aec_profile_parse(NULL, AEC_PROFILE_STRONG), (long)AEC_PROFILE_STRONG,
             "NULL 回 fallback");

    t_eq_str(aec_profile_name(AEC_PROFILE_DEFAULT), "default", "默认档名");
    t_eq_str(aec_profile_name(AEC_PROFILE_STRONG), "strong", "强档名");
    t_eq_str(aec_profile_name(AEC_PROFILE_LITE), "lite", "轻档名");
    t_eq_str(aec_profile_name((aec_profile_t)99), "?", "非法档名兜底");

    aec_tuning_t t;
    t_true(aec_tuning_get(AEC_PROFILE_DEFAULT, &t), "默认档取参成功");
    t_eq_int((long)t.filter_length, 4, "默认档 4 段 = 128ms");
    t_eq_int((long)t.nlp_level, 1, "默认档 NLP AGGR");

    t_true(aec_tuning_get(AEC_PROFILE_STRONG, &t), "强档取参成功");
    t_eq_int((long)t.filter_length, 6, "强档 6 段 = 192ms");
    t_eq_int((long)t.nlp_level, 2, "强档 NLP VERYAGGR");

    t_true(aec_tuning_get(AEC_PROFILE_LITE, &t), "轻档取参成功");
    t_eq_int((long)t.filter_length, 3, "轻档 3 段 = 96ms");
    t_eq_int((long)t.nlp_level, 0, "轻档 NLP NORMAL");

    t_true(!aec_tuning_get((aec_profile_t)AEC_PROFILE_COUNT, &t), "越界档取参失败");
    t_true(!aec_tuning_get((aec_profile_t)99, &t), "非法档取参失败");
    t_true(!aec_tuning_get(AEC_PROFILE_DEFAULT, NULL), "NULL 输出取参失败");

    return t_summary();
}
