/**
 * als_policy.h — TSL2591 原始计数到照度的纯逻辑
 *
 * 为什么单独一层：I2C 寄存器读写只能在真机上验，但「增益/积分时间换算错了」
 * 「IR 分量没剔除」这类错误完全可以在 host 上用假计数穷举。本层不碰 I2C、
 * 不碰 RTOS、不碰 ESP-IDF，只做整数输入到浮点照度的换算。
 *
 * 换算采用 Adafruit TSL2591 库公开公式（LUX_DF=408）：
 *   cpl  = atime_ms * gain / 408
 *   lux1 = (ch0 - 1.64 * ch1) / cpl
 *   lux2 = (0.59 * ch0 - 0.86 * ch1) / cpl
 *   lux  = max(lux1, lux2)，负值按 0 处理
 *
 * 这是近似模型，不是计量级照度；本项目只用它做暗/亮门限与迟滞判断。
 * 若将来要做连续调光曲线，应按装配后的透光罩实测标定。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** CONTROL 寄存器 AGAIN[5:4]，数值与芯片寄存器位图的低 4 位对齐 */
typedef enum {
    ALS_GAIN_LOW  = 0x00, /* 1x   */
    ALS_GAIN_MED  = 0x10, /* 25x  */
    ALS_GAIN_HIGH = 0x20, /* 428x */
    ALS_GAIN_MAX  = 0x30  /* 9876x */
} als_gain_t;

/** CONTROL 寄存器 ATIME[2:0]，码值 0..5 对应 100..600ms */
typedef enum {
    ALS_ATIME_100MS = 0x00,
    ALS_ATIME_200MS = 0x01,
    ALS_ATIME_300MS = 0x02,
    ALS_ATIME_400MS = 0x03,
    ALS_ATIME_500MS = 0x04,
    ALS_ATIME_600MS = 0x05
} als_atime_t;

/** ADC 饱和：16 位满量程读数不可信，换算结果按 0 处理 */
bool als_policy_saturated(uint16_t ch0, uint16_t ch1);

/** 积分时间码 → 毫秒；非法码返回 0 */
uint16_t als_policy_atime_ms(als_atime_t atime);

/** 增益码 → 倍率；非法码返回 0 */
uint16_t als_policy_gain_mult(als_gain_t gain);

/** 原始计数 + 当前配置 → 近似照度（lux）。饱和/非法参数返回 0.0f */
float als_policy_lux(uint16_t ch0, uint16_t ch1, als_gain_t gain, als_atime_t atime);

#ifdef __cplusplus
}
#endif
