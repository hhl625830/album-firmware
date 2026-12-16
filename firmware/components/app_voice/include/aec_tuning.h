/**
 * aec_tuning.h — AEC 参数档位的纯逻辑定义（无 ESP-IDF 依赖，host 可测）
 *
 * 为什么要有这一层：真机没跑之前没有人知道喇叭→麦克风的实际时延与回声强度，
 * 把 `aec_filter_length` / `aec_nlp_level` 散在 afe_port.c 里，调一次就要改代码重烧。
 * 这里把「档位名 → 参数」收成一张表：
 *   - 串口 `aec profile <name>` 只写 NVS，重启生效（AFE 只在开机建一次）；
 *   - `afe_port_init()` 读档位并把参数钉进 esp-sr；
 *   - host 单测直接穷举解析与映射，不碰 esp-sr 预编译库。
 *
 * AEC 模式固定 `AEC_MODE_SR_LOW_COST`（16k 语音识别推荐档）；`SR_HIGH_PERF`
 * 需要大块连续内部 RAM，本板余量不够，不作为档位开放。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AEC_PROFILE_DEFAULT = 0, /**< 4 段 = 128ms，NLP AGGR：当前交付基线 */
    AEC_PROFILE_STRONG  = 1, /**< 6 段 = 192ms，NLP VERYAGGR：真机回声残留时切这档 */
    AEC_PROFILE_LITE    = 2, /**< 3 段 =  96ms，NLP NORMAL：真机 p95 超预算时切这档 */
    AEC_PROFILE_COUNT
} aec_profile_t;

typedef struct {
    uint8_t filter_length; /**< 单位：feed chunk 段数（16k 下每段 512 样本 = 32ms） */
    uint8_t nlp_level;     /**< AEC_NLP_LEVEL_* 的数值（0/1/2），afe_port 内转枚举 */
} aec_tuning_t;

/** 解析档位名：支持 0/1/2 与 default/balanced/strong/lite；非法输入返回 fallback */
aec_profile_t aec_profile_parse(const char *name, aec_profile_t fallback);

/** 档位名（非法档位返回 "?"，仅供日志） */
const char *aec_profile_name(aec_profile_t profile);

/** 取档位参数；非法档位或 out==NULL 返回 false */
bool aec_tuning_get(aec_profile_t profile, aec_tuning_t *out);

#ifdef __cplusplus
}
#endif
