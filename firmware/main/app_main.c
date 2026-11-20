/**
 * app_main.c — 纯装配（开发文档 §1.1）
 *
 * 只做一件事：按固定顺序初始化各域并启动任务。
 * 任何业务判断、协议处理、界面逻辑写在这里都是架构缺陷，应下沉到对应 app_* 组件。
 */
#include <stdio.h>

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_psram.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "app_core.h"

#include "app_audio.h"
#include "app_console.h"
#include "app_display.h"
#include "app_mqtt.h"
#include "app_net.h"
#include "app_ota.h"
#include "app_photo.h"
#include "app_storage.h"
#include "app_touch.h"
#include "app_ui_model.h"
#include "app_voice.h"

static const char *TAG = "app_main";

static void boot_banner(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);

    uint32_t flash_size = 0;
    (void)esp_flash_get_size(NULL, &flash_size);

    APP_LOGI(TAG, "boot", "idf=%s target=%s cores=%d flash=%u psram=%u",
             IDF_VER, CONFIG_IDF_TARGET, chip.cores,
             (unsigned)flash_size, (unsigned)esp_psram_get_size());
}

/* 非致命阶段：失败只降级，不阻断启动（屏幕是唯一强制载体） */
static void stage(const char *name, app_err_t err)
{
    if (err == APP_OK) {
        APP_LOGI(TAG, "stage_ok", "name=%s", name);
    } else {
        APP_LOGW(TAG, "stage_degraded", "name=%s err=%d", name, (int)err);
    }
}

void app_main(void)
{
    boot_banner();

    esp_err_t nvs = nvs_flash_init();
    if (nvs == ESP_ERR_NVS_NO_FREE_PAGES || nvs == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs = nvs_flash_init();
    }
    if (nvs != ESP_OK) {
        APP_LOGE(TAG, "nvs_fail", "err=%d", nvs);
        return;
    }

    /* ---- 1. core：事件总线与运行态，失败即整机不可用 ---- */
    if (app_core_init() != APP_OK || app_core_start() != APP_OK) {
        APP_LOGE(TAG, "core_fail", "");
        return;
    }

    /* ---- 2. 存储 / 视图模型 / 显示 / 触摸 ----
     * touch 必须排在 display 之后：它要往 lvgl_port 建出来的 display 上挂 indev。
     * 顺序反了不是崩溃，是 indev 建不起来（touch 降级、屏照画），但「点了没反应」
     * 这种故障最难查，所以顺序在这里写死并留一句原因。 */
    stage("storage", storage_mount());
    stage("ui_model", ui_model_init());
    stage("display", display_init());
    stage("touch", touch_init());

    /* ---- 3. 网络 / 配对 / 音频 / 语音 ----
     * console 排在 net 之前：net_init() 若因没凭据直接返回，控制台仍然可用 ——
     * 而「没凭据」正是最需要控制台的时刻。
     * pair 紧跟 net 但**不依赖**它成功：未绑定时先把 6 位码输入页放出来（输入是
     * local 动作），提交那一步才需要网络。放在 net_init 内部的话，Wi-Fi 没配好
     * 就永远到不了那一行，屏幕上只剩一句「请配网」，没有任何可点的东西。 */
    stage("console", console_init());
    /* net_init 无 Wi-Fi 凭据时返回 INVALID_STATE（不是整机失败）：此时起 SoftAP
     * 配网页，让手机连热点填账号密码。有凭据就跳过。 */
    const app_err_t net_err = net_init();
    stage("net", net_err);
    if (net_err == APP_ERR_INVALID_STATE) {
        stage("provision", net_provision_start());
    }
    stage("pair", net_pair_start());
    stage("audio", audio_init());
    stage("voice", voice_start());

    /* ---- 4. 照片 / 命令通道 / 升级 ---- */
    stage("photo", photo_init());
    stage("mqtt", mqtt_start());
    stage("ota", ota_init());

    APP_LOGI(TAG, "assembly_done", "uptime_ms=%u", app_core_uptime_ms());

    /* ---- 5. 首屏落在哪一页 ----
     * ui_model_init 把场景置成 BOOT，而「谁负责离开 BOOT」一直没有接上：已绑定的
     * 设备会永远停在启动页，屏幕上看起来就是开机卡住（此前被 OTA 的故障页误打误撞
     * 顶掉了，改成后台失败不上屏之后这个洞才露出来）。
     *
     * 只对已绑定设备收口：未绑定设备正停在配对页，往里塞 IDLE 会把人从键盘上踢下来。
     *
     * 相纸心智（文章「不会断电的电子相纸」）：已绑定设备优先恢复上次那张照片 ——
     * 开机即见画面，而不是空白待机页。恢复失败（没上过图 / 缓存被清 / 换户）自然
     * 落回 IDLE。注意 photo_restore_last 成功时会自己经 EV_PHOTO_READY 切到 SCENE_PHOTO，
     * 这里不能再调 display_show_scene，否则两个写者抢场景。 */
    if (net_is_paired()) {
        const app_err_t restored = photo_restore_last();
        if (restored == APP_OK) {
            APP_LOGI(TAG, "home", "scene=PHOTO(restored)");
        } else {
            stage("home", display_show_scene(SCENE_IDLE));
        }
    } else {
        APP_LOGI(TAG, "home_skip", "reason=unpaired");
    }

    APP_LOGI(TAG, "heap", "psram_free=%u internal_free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}
