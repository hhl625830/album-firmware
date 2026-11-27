/**
 * als_policy.c — TSL2591 照度换算（纯逻辑，host 可测）
 *
 * 无 I2C、无 RTOS、无 ESP-IDF 依赖；run.sh 直接编它做单测。
 */
#include "als_policy.h"

#define ALS_LUX_DF      408.0f
#define ALS_COEF_CH0_B  1.64f
#define ALS_COEF_CH0_C  0.59f
#define ALS_COEF_CH1_D  0.86f
#define ALS_ADC_MAX     0xFFFFU

bool als_policy_saturated(uint16_t ch0, uint16_t ch1)
{
    return (ch0 == ALS_ADC_MAX) || (ch1 == ALS_ADC_MAX);
}

uint16_t als_policy_atime_ms(als_atime_t atime)
{
    if ((uint8_t)atime > (uint8_t)ALS_ATIME_600MS) {
        return 0;
    }
    return (uint16_t)(((uint8_t)atime + 1U) * 100U);
}

uint16_t als_policy_gain_mult(als_gain_t gain)
{
    switch (gain) {
    case ALS_GAIN_LOW:  return 1U;
    case ALS_GAIN_MED:  return 25U;
    case ALS_GAIN_HIGH: return 428U;
    case ALS_GAIN_MAX:  return 9876U;
    default:            return 0;
    }
}

float als_policy_lux(uint16_t ch0, uint16_t ch1, als_gain_t gain, als_atime_t atime)
{
    if (als_policy_saturated(ch0, ch1)) {
        return 0.0f;
    }

    const uint16_t atime_ms = als_policy_atime_ms(atime);
    const uint16_t mult     = als_policy_gain_mult(gain);
    if (atime_ms == 0 || mult == 0) {
        return 0.0f;
    }

    const float cpl  = ((float)atime_ms * (float)mult) / ALS_LUX_DF;
    const float lux1 = ((float)ch0 - ALS_COEF_CH0_B * (float)ch1) / cpl;
    const float lux2 = (ALS_COEF_CH0_C * (float)ch0 - ALS_COEF_CH1_D * (float)ch1) / cpl;

    float lux = (lux1 > lux2) ? lux1 : lux2;
    if (lux < 0.0f) {
        lux = 0.0f;
    }
    return lux;
}
