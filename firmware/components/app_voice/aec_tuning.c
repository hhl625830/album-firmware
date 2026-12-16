/**
 * aec_tuning.c — AEC 参数档位表与解析（纯逻辑，见 aec_tuning.h）
 *
 * 这里不 include esp-sr：NLP 枚举以数值 0/1/2 存，afe_port.c 转成
 * AEC_NLP_LEVEL_*。这样本文件能在 host 上用 cc + sanitizer 穷举。
 */
#include "aec_tuning.h"

#include <string.h>

typedef struct {
    const char  *name;
    uint8_t      filter_length;
    uint8_t      nlp_level;
} aec_profile_entry_t;

/* 顺序必须与 aec_profile_t 枚举一致；NVS 存的也是这个序号。 */
static const aec_profile_entry_t s_profiles[AEC_PROFILE_COUNT] = {
    { "default", 4U, 1U }, /* AEC_NLP_LEVEL_AGGR */
    { "strong",  6U, 2U }, /* AEC_NLP_LEVEL_VERYAGGR */
    { "lite",    3U, 0U }, /* AEC_NLP_LEVEL_NORMAL */
};

aec_profile_t aec_profile_parse(const char *name, aec_profile_t fallback)
{
    if (name == NULL) {
        return fallback;
    }
    for (int i = 0; i < (int)AEC_PROFILE_COUNT; i++) {
        if (strcmp(name, s_profiles[i].name) == 0) {
            return (aec_profile_t)i;
        }
    }
    /* 数字别名：串口敲 aec profile 1 与敲 strong 等价，不靠字符串大小写 */
    if (strcmp(name, "0") == 0) {
        return AEC_PROFILE_DEFAULT;
    }
    if (strcmp(name, "1") == 0) {
        return AEC_PROFILE_STRONG;
    }
    if (strcmp(name, "2") == 0) {
        return AEC_PROFILE_LITE;
    }
    if (strcmp(name, "balanced") == 0) {
        return AEC_PROFILE_DEFAULT;
    }
    return fallback;
}

const char *aec_profile_name(aec_profile_t profile)
{
    if ((int)profile < 0 || (int)profile >= (int)AEC_PROFILE_COUNT) {
        return "?";
    }
    return s_profiles[(int)profile].name;
}

bool aec_tuning_get(aec_profile_t profile, aec_tuning_t *out)
{
    if (out == NULL || (int)profile < 0 || (int)profile >= (int)AEC_PROFILE_COUNT) {
        return false;
    }
    out->filter_length = s_profiles[(int)profile].filter_length;
    out->nlp_level     = s_profiles[(int)profile].nlp_level;
    return true;
}
