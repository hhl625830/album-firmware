/**
 * app_als.h — TSL2591 环境光传感器驱动骨架
 *
 * 硬件前提：TSL2591 挂在板级 I2C 总线（i2c_master）上，7 位地址 0x29。
 * 该地址与 GT1151(0x14)、ES8389(默认 0x10) 均不冲突，不需要改板级配置。
 *
 * 本模块不建任务：采样由调用方（后续是电源策略/LVGL 低频定时器）驱动。
 * 这样做的原因与 app_touch 一致 —— 少一个任务、少一把锁、少一处优先级反转；
 * 20ms 实时域更不应被一个 1Hz 的传感器采样打扰。
 *
 * 对外 API 只返回 app_err_t（app_err.h 的全局约定），I2C 错误在驱动内转换为
 * APP_ERR_MOUNT / APP_ERR_IO / APP_ERR_INVALID_STATE，不向上传播 esp_err_t。
 */
#pragma once

#include "als_policy.h"
#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 一次采样的最小公开形状：原始计数 + 换算照度 + 饱和标记 */
typedef struct {
    uint16_t ch0;        /* Channel 0：可见光 + 红外 */
    uint16_t ch1;        /* Channel 1：红外 */
    float    lux;        /* 近似照度，饱和时为 0 */
    bool     saturated;  /* ADC 满量程，读数不可信 */
} als_sample_t;

/**
 * 探测 TSL2591 并完成默认配置。
 *
 * 幂等：已初始化时直接返回 APP_OK。失败不留下半初始化状态（设备句柄会移除）。
 * 默认配置：ALS_GAIN_MED(25x) + ALS_ATIME_200MS，覆盖室内 10~500 lux 的门限判断。
 */
app_err_t als_init(void);

/** 是否已经成功初始化（未初始化时读函数返回 APP_ERR_INVALID_STATE） */
bool als_ready(void);

/**
 * 采样一次。等待 AVALID 有界超时（积分时间 + 100ms），不会无限阻塞。
 * 输出参数不可为 NULL；失败时不写 *out。
 */
app_err_t als_read(als_sample_t *out);

/** 只要照度的便捷入口；*out 不可为 NULL */
app_err_t als_read_lux(float *out);

/**
 * 非阻塞轮询读数：供实时域的低频节拍使用（例如 display 的 1Hz timer）。
 *
 * 第一次调用只发起积分并返回 APP_ERR_BUSY；下一次调用读 AVALID 并换算 lux，
 * 成功时返回 APP_OK。采样周期为调用周期的两倍。
 * 整个过程无 vTaskDelay、无互斥等待、I2C 超时被压到 10ms —— 不会吃掉 33ms 帧期限。
 */
app_err_t als_poll_lux(float *out);

/** 运行期改增益/积分时间；会写 CONTROL 寄存器并自动等待一个积分周期 */
app_err_t als_set_config(als_gain_t gain, als_atime_t atime);

/**
 * 关闭 ALS 并移除 I2C 设备句柄。
 * 不删除总线：总线归板级管理器所有，删除会影响触摸与 codec。
 */
app_err_t als_deinit(void);

#ifdef __cplusplus
}
#endif
