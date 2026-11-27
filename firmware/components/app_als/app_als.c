/**
 * app_als.c — TSL2591 环境光传感器（驱动骨架）
 *
 * 分工：
 *   als_policy.c  纯逻辑：原始计数 + 配置 → 近似照度（host 可断言）
 *   本文件         板级 I2C 挂载、寄存器读写、有界等待与错误映射
 *
 * 为什么复用板级 I2C 而不是自己新建总线：
 *   SDA GPIO0 / SCL GPIO1 已被 GT1151 与 ES8389 使用。新建 master 会双重占用
 *   同一组引脚；这里通过 esp_board_manager_get_periph_handle("i2c_master") 取
 *   已有句柄，再挂一个 0x29 的设备节点。
 *
 * 当前阶段只做驱动骨架：不建任务、不发事件、不接显示策略。调用方后续用
 * 1Hz 定时器或电源策略驱动 als_read() 即可。
 */
#include "app_als.h"

#include <stdint.h>

#include "app_log.h"
#include "driver/i2c_master.h"
#include "esp_board_manager.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "app_als";

/* ---- 芯片常量 ---------------------------------------------------------- */
#define ALS_I2C_PERIPH_NAME   "i2c_master"
#define ALS_I2C_ADDR          0x29U
#define ALS_I2C_SPEED_HZ      100000U
#define ALS_I2C_TIMEOUT_MS    100U
#define ALS_DEVICE_ID         0x50U

#define ALS_REG_ENABLE        0x00U
#define ALS_REG_CONTROL       0x01U
#define ALS_REG_DEVICE_ID     0x12U
#define ALS_REG_STATUS        0x13U
#define ALS_REG_C0DATA        0x14U
#define ALS_REG_C1DATA        0x16U

#define ALS_CMD_SELECT        0x80U
#define ALS_CMD_WORD          0x20U

#define ALS_ENABLE_POWEROFF   0x00U
#define ALS_ENABLE_POWERON    0x01U
#define ALS_ENABLE_AEN        0x02U
#define ALS_STATUS_AVALID     0x10U

#define ALS_LOCK_TIMEOUT_MS   100U
#define ALS_KICK_DELAY_MS     2U
#define ALS_POLL_STEP_MS      10U
#define ALS_READY_MARGIN_MS   100U
#define ALS_POLL_I2C_TIMEOUT_MS 10U /* 实时域轮询用：单笔 I2C 最长 10ms */

/* ---- 静态状态（无运行期堆分配） --------------------------------------- */
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool         s_ready;
static als_gain_t   s_gain  = ALS_GAIN_MED;
static als_atime_t  s_atime = ALS_ATIME_200MS;
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buf;
static bool s_poll_pending; /* 非阻塞轮询：已发起积分，等下一次调用取数 */

static app_err_t als_map_err(esp_err_t err)
{
    switch (err) {
    case ESP_OK:               return APP_OK;
    case ESP_ERR_TIMEOUT:      return APP_ERR_TIMEOUT;
    case ESP_ERR_NO_MEM:       return APP_ERR_NO_MEM;
    case ESP_ERR_INVALID_ARG:  return APP_ERR_INVALID_ARG;
    default:                   return APP_ERR_IO;
    }
}

static app_err_t als_lock(void)
{
    if (s_lock == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    return (xSemaphoreTake(s_lock, pdMS_TO_TICKS(ALS_LOCK_TIMEOUT_MS)) == pdTRUE)
           ? APP_OK : APP_ERR_TIMEOUT;
}

static app_err_t als_try_lock(void)
{
    if (s_lock == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    return (xSemaphoreTake(s_lock, 0) == pdTRUE) ? APP_OK : APP_ERR_BUSY;
}

static void als_unlock(void)
{
    if (s_lock != NULL) {
        (void)xSemaphoreGive(s_lock);
    }
}

/* ---- 寄存器访问 -------------------------------------------------------- */
static esp_err_t reg_write_t(uint8_t reg, uint8_t val, uint32_t timeout_ms)
{
    uint8_t buf[2] = { (uint8_t)(ALS_CMD_SELECT | reg), val };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), timeout_ms);
}

static esp_err_t reg_write(uint8_t reg, uint8_t val)
{
    return reg_write_t(reg, val, ALS_I2C_TIMEOUT_MS);
}

static esp_err_t reg_read_t(uint8_t reg, uint8_t *val, uint32_t timeout_ms)
{
    if (val == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t cmd = (uint8_t)(ALS_CMD_SELECT | reg);
    return i2c_master_transmit_receive(s_dev, &cmd, 1U, val, 1U, timeout_ms);
}

static esp_err_t reg_read(uint8_t reg, uint8_t *val)
{
    return reg_read_t(reg, val, ALS_I2C_TIMEOUT_MS);
}

static esp_err_t word_read_t(uint8_t reg, uint16_t *out, uint32_t timeout_ms)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t cmd = (uint8_t)(ALS_CMD_SELECT | ALS_CMD_WORD | reg);
    uint8_t rx[2] = { 0, 0 };

    const esp_err_t err = i2c_master_transmit_receive(s_dev, &cmd, 1U, rx, sizeof(rx),
                                                     timeout_ms);
    if (err != ESP_OK) {
        return err;
    }
    *out = (uint16_t)rx[0] | ((uint16_t)rx[1] << 8);
    return ESP_OK;
}

static esp_err_t word_read(uint8_t reg, uint16_t *out)
{
    return word_read_t(reg, out, ALS_I2C_TIMEOUT_MS);
}

/** 重新装填积分器：关 AEN 再开，避免连续两次读到同一个旧样本 */
static esp_err_t als_kick_t(uint32_t timeout_ms)
{
    esp_err_t err = reg_write_t(ALS_REG_ENABLE, ALS_ENABLE_POWERON, timeout_ms);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(ALS_KICK_DELAY_MS));
    return reg_write_t(ALS_REG_ENABLE, ALS_ENABLE_POWERON | ALS_ENABLE_AEN, timeout_ms);
}

static esp_err_t als_kick(void)
{
    return als_kick_t(ALS_I2C_TIMEOUT_MS);
}

/** 等 AVALID；预算 = 积分时间 + 100ms，每 10ms 查询一次，绝不无限阻塞 */
static esp_err_t als_wait_avail(void)
{
    const uint32_t budget_ms = (uint32_t)als_policy_atime_ms(s_atime) + ALS_READY_MARGIN_MS;

    for (uint32_t waited = 0; waited <= budget_ms; waited += ALS_POLL_STEP_MS) {
        uint8_t status = 0;
        const esp_err_t err = reg_read(ALS_REG_STATUS, &status);
        if (err != ESP_OK) {
            return err;
        }
        if ((status & ALS_STATUS_AVALID) != 0U) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(ALS_POLL_STEP_MS));
    }
    return ESP_ERR_TIMEOUT;
}

static esp_err_t als_apply_config(void)
{
    const uint8_t ctl = (uint8_t)((uint8_t)s_gain | (uint8_t)s_atime);
    return reg_write(ALS_REG_CONTROL, ctl);
}

static bool als_config_valid(als_gain_t gain, als_atime_t atime)
{
    const uint16_t mult = als_policy_gain_mult(gain);
    const uint16_t ms   = als_policy_atime_ms(atime);
    return (mult != 0U) && (ms != 0U);
}

/* ---- 对外 API ---------------------------------------------------------- */
app_err_t als_init(void)
{
    if (s_ready) {
        return APP_OK;
    }

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
        if (s_lock == NULL) {
            APP_LOGE(TAG, "lock_fail", "stage=static_mutex");
            return APP_ERR_NO_MEM;
        }
    }

    app_err_t out = als_lock();
    if (out != APP_OK) {
        return out;
    }

    s_bus = NULL;
    s_dev = NULL;

    do {
        if (!esp_board_manager_check_name(ALS_I2C_PERIPH_NAME)) {
            APP_LOGW(TAG, "bus_absent", "periph=%s", ALS_I2C_PERIPH_NAME);
            out = APP_ERR_NOT_SUPPORTED;
            break;
        }

        void *bus = NULL;
        esp_err_t err = esp_board_manager_get_periph_handle(ALS_I2C_PERIPH_NAME, &bus);
        if (err != ESP_OK || bus == NULL) {
            APP_LOGW(TAG, "bus_fail", "err=%d", (int)err);
            out = APP_ERR_MOUNT;
            break;
        }
        s_bus = (i2c_master_bus_handle_t)bus;

        const i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address  = ALS_I2C_ADDR,
            .scl_speed_hz    = ALS_I2C_SPEED_HZ,
        };
        err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
        if (err != ESP_OK) {
            APP_LOGW(TAG, "add_dev_fail", "err=%d addr=0x%02x", (int)err, (unsigned)ALS_I2C_ADDR);
            out = APP_ERR_MOUNT;
            break;
        }

        uint8_t id = 0;
        err = reg_read(ALS_REG_DEVICE_ID, &id);
        if (err != ESP_OK) {
            APP_LOGW(TAG, "id_read_fail", "err=%d", (int)err);
            out = als_map_err(err);
            break;
        }
        if (id != ALS_DEVICE_ID) {
            APP_LOGW(TAG, "id_mismatch", "id=0x%02x want=0x%02x", (unsigned)id,
                     (unsigned)ALS_DEVICE_ID);
            out = APP_ERR_NOT_SUPPORTED;
            break;
        }

        err = reg_write(ALS_REG_ENABLE, ALS_ENABLE_POWERON);
        if (err != ESP_OK) {
            out = als_map_err(err);
            break;
        }
        err = als_apply_config();
        if (err != ESP_OK) {
            out = als_map_err(err);
            break;
        }

        s_ready = true;
        s_poll_pending = false;
        APP_LOGI(TAG, "ready", "addr=0x%02x gain=0x%02x atime=%u", (unsigned)ALS_I2C_ADDR,
                 (unsigned)s_gain, (unsigned)als_policy_atime_ms(s_atime));
    } while (0);

    if (out != APP_OK && s_dev != NULL) {
        (void)i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        s_bus = NULL;
    }

    als_unlock();
    return out;
}

bool als_ready(void)
{
    return s_ready;
}

app_err_t als_read(als_sample_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    app_err_t err = als_lock();
    if (err != APP_OK) {
        return err;
    }
    if (!s_ready || s_dev == NULL) {
        als_unlock();
        return APP_ERR_INVALID_STATE;
    }

    als_sample_t sample = { 0 };
    esp_err_t e = als_kick();
    if (e == ESP_OK) {
        e = als_wait_avail();
    }
    if (e == ESP_OK) {
        e = word_read(ALS_REG_C0DATA, &sample.ch0);
    }
    if (e == ESP_OK) {
        e = word_read(ALS_REG_C1DATA, &sample.ch1);
    }
    err = als_map_err(e);

    if (err == APP_OK) {
        sample.saturated = als_policy_saturated(sample.ch0, sample.ch1);
        sample.lux = als_policy_lux(sample.ch0, sample.ch1, s_gain, s_atime);
        *out = sample;
    } else {
        APP_LOGW(TAG, "read_fail", "err=%d", (int)e);
    }

    als_unlock();
    return err;
}

app_err_t als_read_lux(float *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    als_sample_t sample;
    const app_err_t err = als_read(&sample);
    if (err == APP_OK) {
        *out = sample.lux;
    }
    return err;
}

app_err_t als_poll_lux(float *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    const app_err_t lock_err = als_try_lock();
    if (lock_err != APP_OK) {
        return lock_err;
    }
    if (!s_ready || s_dev == NULL) {
        als_unlock();
        return APP_ERR_INVALID_STATE;
    }

    esp_err_t e;
    if (!s_poll_pending) {
        /* 第一拍只发起积分。als_kick 内 2ms 延迟是为了避免读到上一帧的旧样本，
         * 其代价远小于 33ms 帧预算；后续两笔 I2C 也都在 10ms 超时内。 */
        e = als_kick_t(ALS_POLL_I2C_TIMEOUT_MS);
        if (e == ESP_OK) {
            s_poll_pending = true;
        }
        als_unlock();
        return (e == ESP_OK) ? APP_ERR_BUSY : als_map_err(e);
    }

    uint8_t status = 0;
    e = reg_read_t(ALS_REG_STATUS, &status, ALS_POLL_I2C_TIMEOUT_MS);
    if (e != ESP_OK) {
        als_unlock();
        return als_map_err(e);
    }
    if ((status & ALS_STATUS_AVALID) == 0U) {
        /* 积分未完成：保持 pending，下一拍再取，不阻塞等待 */
        als_unlock();
        return APP_ERR_BUSY;
    }

    als_sample_t sample = { 0 };
    e = word_read_t(ALS_REG_C0DATA, &sample.ch0, ALS_POLL_I2C_TIMEOUT_MS);
    if (e == ESP_OK) {
        e = word_read_t(ALS_REG_C1DATA, &sample.ch1, ALS_POLL_I2C_TIMEOUT_MS);
    }
    s_poll_pending = false;

    if (e == ESP_OK) {
        sample.saturated = als_policy_saturated(sample.ch0, sample.ch1);
        sample.lux = als_policy_lux(sample.ch0, sample.ch1, s_gain, s_atime);
        *out = sample.lux;
    } else {
        APP_LOGW(TAG, "poll_read_fail", "err=%d", (int)e);
    }
    als_unlock();
    return als_map_err(e);
}

app_err_t als_set_config(als_gain_t gain, als_atime_t atime)
{
    if (!als_config_valid(gain, atime)) {
        return APP_ERR_INVALID_ARG;
    }

    app_err_t err = als_lock();
    if (err != APP_OK) {
        return err;
    }
    if (!s_ready || s_dev == NULL) {
        als_unlock();
        return APP_ERR_INVALID_STATE;
    }

    s_gain  = gain;
    s_atime = atime;
    s_poll_pending = false; /* 积分参数已变，旧样本作废 */

    esp_err_t e = als_apply_config();
    if (e == ESP_OK) {
        e = als_kick();
    }
    if (e == ESP_OK) {
        e = als_wait_avail();
    }
    err = als_map_err(e);

    if (err == APP_OK) {
        APP_LOGI(TAG, "config", "gain=0x%02x atime=%u", (unsigned)gain,
                 (unsigned)als_policy_atime_ms(atime));
    } else {
        APP_LOGW(TAG, "config_fail", "err=%d", (int)e);
    }

    als_unlock();
    return err;
}

app_err_t als_deinit(void)
{
    app_err_t err = als_lock();
    if (err != APP_OK) {
        return err;
    }
    if (!s_ready) {
        als_unlock();
        return APP_OK;
    }

    app_err_t out = APP_OK;
    const esp_err_t e = reg_write(ALS_REG_ENABLE, ALS_ENABLE_POWEROFF);
    if (e != ESP_OK) {
        out = als_map_err(e);
        APP_LOGW(TAG, "poweroff_fail", "err=%d", (int)e);
    }

    if (s_dev != NULL) {
        const esp_err_t rerr = i2c_master_bus_rm_device(s_dev);
        if (rerr != ESP_OK && out == APP_OK) {
            out = als_map_err(rerr);
            APP_LOGW(TAG, "rm_dev_fail", "err=%d", (int)rerr);
        }
        s_dev = NULL;
    }
    s_bus   = NULL;
    s_ready = false;
    s_poll_pending = false;

    als_unlock();
    return out;
}
