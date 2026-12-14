/**
 * app_main.c — 纯装配（开发文档 §1.1）
 *
 * 只做一件事：按固定顺序初始化各域并启动任务。
 * 任何业务判断、协议处理、界面逻辑写在这里都是架构缺陷，应下沉到对应 app_* 组件。
 */
#include <stdio.h>

#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "app_core.h"
#include "app_key.h"

#include "esp_board_device.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "dev_button.h"
#include "iot_button.h"

#include "app_als.h"
#include "app_audio.h"
#include "app_ble.h"
#include "app_console.h"
#include "app_display.h"
#include "app_mqtt.h"
#include "app_net.h"
#include "app_ota.h"
#include "app_photo.h"
#include "app_storage.h"
#include "app_touch.h"
#include "app_wifisetup.h"
#include "app_ui_model.h"
#include "app_voice.h"

#include "telemetry.h"

static const char *TAG = "app_main";

static void boot_banner(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);

    uint32_t flash_size = 0;
    (void)esp_flash_get_size(NULL, &flash_size);

    /* 固件身份只认 ELF SHA。Compile time 不作数：ccache 会把它冻结，同一串能
     * 横跨不同源码轮次。真机证据按 elf= 分组，跨组数字不做减法（S31 手记口径）。 */
    /* 复位原因跟着固件身份同帧打印：coredump 已落 flash，但如果 boot 行不说
     * 「这次是 PANIC/看门狗/普通上电」，掉电重启与真崩溃在日志里长得一样。
     * app_core 的 core_ready 也会打 reset，两处口径同源（都来自 esp_reset_reason），
     * 这里补一条是为了让最早那一行就能定性，不必等 core 初始化完。 */
    APP_LOGI(TAG, "boot", "idf=%s target=%s cores=%d flash=%u psram=%u elf=%s rst=%s",
             IDF_VER, CONFIG_IDF_TARGET, chip.cores,
             (unsigned)flash_size, (unsigned)esp_psram_get_size(),
             esp_app_get_elf_sha256_str(), app_core_reset_reason());
}

/* 非致命阶段：失败只降级，不阻断启动（屏幕是唯一强制载体） */
static void stage(const char *name, app_err_t err)
{
    /* 内部 RAM 剩余量跟着每个阶段一起报：I2S DMA 描述符与大栈任务都只能落在
     * 内部 RAM，缺内存时的表现是「某个外设莫名其妙初始化失败」，看错误码根本
     * 指不到内存上。带上这些数，谁吃掉的、在哪一步吃掉的，一眼就分期。
     *
     * 总量与连续块分开报（S31 手记第十篇）：I2S DMA 描述符、voice 8~12KB 连续栈
     * 要的是「一块够大的」，不是「总量够」。只看 inner_free 会得出「还剩几十 KB
     * 怎么会失败」的错误结论——碎片化时 largest 才是真相。这里与 60s 遥测的
     * heap_int / heap_int_largest 同一口径，启动期与稳态期能对账。 */
    const size_t inner  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    if (err == APP_OK) {
        APP_LOGI(TAG, "stage_ok", "name=%s inner_free=%u inner_largest=%u",
                 name, (unsigned)inner, (unsigned)largest);
    } else {
        APP_LOGW(TAG, "stage_degraded", "name=%s err=%d inner_free=%u inner_largest=%u",
                 name, (int)err, (unsigned)inner, (unsigned)largest);
    }
}

/**
 * 板级 ADC 按键回调。BSP 已经把 VOL± / MODE / SET 归一成 4 个逻辑键，
 * 并在 user_data 里传回 label；这里只做「标签 → app_key_id」和按下/抬起，
 * 手势（短按/长按/取消）仍由 app_core 的 app_key 纯逻辑判定。
 */
static void on_board_key(void *arg, void *data)
{
    button_handle_t btn = (button_handle_t)arg;
    const button_event_t ev = iot_button_get_event(btn);
    bool down;
    if (ev == BUTTON_PRESS_DOWN) {
        down = true;
    } else if (ev == BUTTON_PRESS_UP || ev == BUTTON_LONG_PRESS_UP) {
        down = false;
    } else {
        return;
    }

    const app_key_id_t id = app_key_from_label((const char *)data);
    if (id == APP_KEY_ID_MAX) {
        APP_LOGW(TAG, "key_unknown", "label=%s", (data != NULL) ? (const char *)data : "null");
        return;
    }
    APP_LOGI(TAG, "key", "id=%d down=%d", (int)id, (int)down);
    app_core_key_feed(id, down);
}

/**
 * 接上 4 个 ADC 按键。此前 BSP 只生成了 adc_button_group 配置，从未有人初始化
 * 或注册回调，所以 SET 按下去连一条日志都没有 —— T04 的 app_key 是纯逻辑，
 * 必须由装配层把这根线接上。失败只降级为「物理键不可用」，屏幕与触摸照常。
 */
static app_err_t keys_init(void)
{
    esp_err_t err = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_ADC_BUTTON_GROUP);
    if (err != ESP_OK) {
        APP_LOGE(TAG, "keys_fail", "stage=init err=%s", esp_err_to_name(err));
        return APP_ERR_IO;
    }
    err = esp_board_device_callback_register(
        ESP_BOARD_DEVICE_NAME_ADC_BUTTON_GROUP, (void *)on_board_key, NULL);
    if (err != ESP_OK) {
        APP_LOGE(TAG, "keys_fail", "stage=callback err=%s", esp_err_to_name(err));
        return APP_ERR_IO;
    }
    APP_LOGI(TAG, "keys_ready", "set=qr mode=reprovision vol=audio");
    return APP_OK;
}

/* ---- 配对成功之后：把蓝牙那 35KB 还回去 ----
 *
 * 在 need_ble 成立的那一轮启动里，蓝牙是「配网 + 配对」的必需品。配对一完成它就
 * 没有任何用途了：换 Wi-Fi、换账号都要先解绑，而解绑会把设备打回未绑定态、重启，
 * 蓝牙自然又开。
 *
 * 但 BLE 栈**没法在运行时卸载**：NimBLE 的 host 任务、GATT 表、控制器缓冲一旦起来
 * 就退不回去（没有 teardown API）。所以回收只有一个手段 —— 重启一次。而这一次
 * 重启是有收益的：
 *   - 不重启：蓝牙常驻 35KB，语音那 32KB AFE 要等到下次上电才可能有位置；
 *   - 重启后：立刻回到「已配置」档位，空间还给麦克风，稳态还少一路射频，
 *     Wi-Fi 的 coex 抖动一起消失。
 *
 * 2 秒延迟是给两件事留时间：屏幕把「配对成功」亮出来（只闪一帧等于没看见），
 * 以及手机收完最后一条 STATUS 通知。手机收到 BOUND 之后是自己去 /households/me
 * 复核的，那条请求走云端，不看这台设备的蓝牙还在不在。
 */
#define PAIR_REBOOT_DELAY_MS 2000

/* 本轮启动是否带了蓝牙。只在装配层知道（need_ble），所以状态留在装配层 */
static bool s_ble_boot;

static void reboot_after_pair_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(PAIR_REBOOT_DELAY_MS));
    APP_LOGI(TAG, "reboot", "reason=pair_done,reclaim=ble");
    esp_restart();
}

static void on_pair_bound(const app_event_t *ev, void *ctx)
{
    (void)ev;
    (void)ctx;
    /* 走 AP + 配对码兜底老路的机器没有蓝牙在跑，也就没有要还的资源：
     * 白白重启一次只是让用户多等 3 秒开机动画，所以跳过。 */
    if (!s_ble_boot) {
        return;
    }
    /* 用一次性任务而不是就地 vTaskDelay：这个回调跑在**事件分发任务**里，
     * 就地阻塞 2s 会让「配对成功」那一帧根本发不出去 —— 屏上卡在配对页两秒
     * 然后黑掉重启，看起来像配对把设备搞崩了。 */
    /* 必须走 app_task_create()：核/优先级/栈只在 app_task.c 表里定义（§4.2.2），
     * 直接 xTaskCreate 会被 check_fw_rt.sh 拦下。重复事件（同一轮绑定回执重投）按
     * 「已排程」处理，不当成错误。 */
    const app_err_t err = app_task_create(APP_TASK_PAIR_REBOOT, reboot_after_pair_task, NULL);
    if (err == APP_ERR_NO_MEM) {
        APP_LOGW(TAG, "reboot_skip", "reason=no_mem");
    } else if (err != APP_OK) {
        APP_LOGW(TAG, "reboot_skip", "reason=already_scheduled err=%d", (int)err);
    }
}

/**
 * 扫码绑定路径的重启时机 —— 与 claim 路径分开判。
 *
 * claim 是设备自己换凭据，成功时必然已经联网，所以拿到 BOUND 就能重启。
 * 扫码绑定反过来：手机替设备定归属，凭据经 BLE 写进来时设备**可能一张 Wi-Fi
 * 都没配**。此刻重启会直接打断紧接着的配网写入，用户看到的是「刚说绑定成功就断了」。
 *
 * 所以这条路径等它真的拿到 IP 再回收蓝牙：s_ble_boot（本次启动带蓝牙）
 * 且 net_is_paired()（归属已落地）同时成立才重启；Wi-Fi 一直连不上就不重启，
 * BLE 保持在线，用户能随时重试。
 */
static void on_net_up(const app_event_t *ev, void *ctx)
{
    (void)ev;
    (void)ctx;
    if (!s_ble_boot || !net_is_paired()) {
        return;
    }
    const app_err_t err = app_task_create(APP_TASK_PAIR_REBOOT, reboot_after_pair_task, NULL);
    if (err == APP_ERR_NO_MEM) {
        APP_LOGW(TAG, "reboot_skip", "reason=no_mem");
    } else if (err != APP_OK) {
        APP_LOGW(TAG, "reboot_skip", "reason=already_scheduled err=%d", (int)err);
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

    /* 物理键是纯本地入口：越早接上越好，SET 出码不依赖网络/显示初始化完成。
     * 失败只降级，不阻断后面的主链。 */
    stage("keys", keys_init());

    /* ---- 2. 存储 / 视图模型 / 显示 / 触摸 ----
     * touch 必须排在 display 之后：它要往 lvgl_port 建出来的 display 上挂 indev。
     * 顺序反了不是崩溃，是 indev 建不起来（touch 降级、屏照画），但「点了没反应」
     * 这种故障最难查，所以顺序在这里写死并留一句原因。 */
    stage("storage", storage_mount());
    /* 环境光先于 display：display 的 1Hz 熄屏节拍会在首拍就调用 als_poll_lux。
     * 传感器不在板上时 als_init 返回 NOT_SUPPORTED，只降级为纯时间基线熄屏。 */
    stage("als", als_init());
    stage("ui_model", ui_model_init());
    stage("display", display_init());
    stage("touch", touch_init());

    /* ---- 3. 控制台 ----
     * console 排在 net 之前：net_init() 若因没凭据直接返回，控制台仍然可用 ——
     * 而「没凭据」正是最需要控制台的时刻。 */
    stage("console", console_init());

    /* ---- 4. 网络 / 配对 ----
     * 网络先起：它是所有联网功能的前提，而且**对内存形状不挑**（小块也能用），
     * 起完之后才知道这台机器有没有完成设置 —— 下一步 BLE 开不开由它决定。
     *
     * pair 紧跟 net 但**不依赖**它成功：未绑定时先把 6 位码输入页放出来（输入是
     * local 动作），提交那一步才需要网络。放在 net_init 内部的话，Wi-Fi 没配好
     * 就永远到不了那一行，屏幕上只剩一句「请配网」，没有任何可点的东西。 */
    /* net_init 无 Wi-Fi 凭据时返回 INVALID_STATE（不是整机失败）：此时起 SoftAP
     * 配网页，让手机连热点填账号密码。有凭据就跳过。 */
    const app_err_t net_err = net_init();
    stage("net", net_err);
    if (net_err == APP_ERR_INVALID_STATE) {
        stage("provision", net_provision_start());
    }
    stage("pair", net_pair_start());

    /* ---- 5. 蓝牙：按生命周期出场，不是常驻 ----
     * 蓝牙控制器常驻要吃 **35KB 内部 RAM**，而 Wi-Fi 起来之后内部 RAM 只剩 71KB，
     * 里面还得塞 I2S 的 DMA 描述符（必须落在 DMA 可达区）和 voice / photo 的
     * 8~12KB **连续**栈。三样一起要就必然有人倒下 —— 实测症状是：
     *   E i2s_common: i2s_alloc_dma_desc: allocate DMA buffer failed
     *   E app_core:   event=task_fail name=voice stack=8192
     * 错误码分别是 -301 / -2，两个都指不到内存，很容易误判成 codec 坏或蓝牙抢
     * CPU。所以不能让他们共存，而要让它们**分时**存在。
     *
     * 分界点是「这台机器设置好没有」：配网/配对完成之前蓝牙是必需品，完成之后
     * 它一点用都没有（换 Wi-Fi、换账号都从「解除绑定」重来，那时设备已经重启
     * 回未绑定态，蓝牙自然又开了）。已绑定的机器因此把 35KB 整块还给麦克风与
     * 语音，而且稳态下少一路射频，Wi-Fi 的 coex 抖动也一起消失。
     *
     * 仍然「排在 pair 之后」：广播名要用 SN（prov_ap_ssid 从它派生），状态回执
     * 要订阅 EV_PAIR_BOUND / EV_PAIR_PROGRESS —— 订阅者先到位才不会漏掉「插电
     * 那一刻就配对成功」这种极快路径。
     * 失败不阻断：没有蓝牙时配网走 AP 老路，其余功能完全不受影响。 */
    const bool need_ble = (net_err == APP_ERR_INVALID_STATE) || !net_is_paired();
    s_ble_boot = need_ble;
    if (need_ble) {
        stage("ble", ble_init());
        /* 订阅「配对成功 → 重启」：注册点必须在 ble_init 之前后都可以，但**不晚于
         * 用户能配对**。放在这里是因为 s_ble_boot 刚好在这行赋值完毕。 */
        if (app_event_subscribe(EV_PAIR_BOUND, on_pair_bound, NULL) != APP_OK) {
            APP_LOGW(TAG, "subscribe_fail", "event=pair_bound hint=ble_will_stay");
        }
        /* 扫码绑定路径的重启条件（见 on_net_up）：凭据先到、联网后到，顺序与 claim 相反 */
        if (app_event_subscribe(EV_NET_UP, on_net_up, NULL) != APP_OK) {
            APP_LOGW(TAG, "subscribe_fail", "event=net_up hint=ble_will_stay");
        }
    } else {
        APP_LOGI(TAG, "stage_skip", "name=ble reason=configured(状态：蓝牙已关闭，35KB 还给了麦克风)");
    }

    /* ---- 6. 音频 / 照片 / 语音 ----
     * 语音（AFE + WakeNet）要一块 32KB 的内部 RAM + 8192 连续栈。历史上它被判过
     * 「不可能」：开机只有 171KB，Wi-Fi 占 78KB、I2S 的 DMA 约 22KB、BLE 35KB、
     * photo 栈 12KB —— 全加完只剩 5.5KB，实测直接 Load access fault 崩在
     * photo_init 前后。但那是**未绑定态（蓝牙在跑）**的账，不是全部档位。
     *
     * 已绑定态不启蓝牙（见上面 need_ble），35KB 早已归还：audio 之后约 94KB，
     * photo 栈与语音合计约 52KB，启动完仍余约 42KB，不比未绑定态（46KB）紧多少。
     * 所以语音不需要从别处「挪」预算，只需要把自己放进这个**已经存在的窗口** ——
     * 与 BLE 互斥。
     *
     * 产品上两条需求时间轴没有交集：未绑定要先配网、且一张照片都没有，语音找照片
     * 没有意义；已绑定换 Wi-Fi 必须解绑重启（重启回未绑定态，蓝牙自然又开），此时
     * 有照片、才需要语音。配对成功后的自动重启（on_pair_bound）就是切换点，不需要
     * 新增任何链路。
     *
     * 顺序：voice 排在 photo 之后。photo_init 与末尾 photo_restore_last 决定开机
     * 第一屏，是业务必需；语音是增强项。且 photo 栈 12KB > voice 栈 8KB，碎片场景
     * 下先满足大块的成功率更高（上文记录的 i2s_alloc_dma_desc / voice task_fail
     * 正是小块先占了洞）。未绑定态 voice 不启动，这个顺序变化对它零影响。
     *
     * 唯一未定量项是 DIRAM 静态占用：VOICE_ENABLED 0 时 libapp_voice.a 仅 1857B
     * （链接器把未引用代码整个回收了），改成运行期判定后 esp-sr 的 AFE + WakeNet
     * 会实打实进固件。flash 余 2.1MB 没问题，DIRAM 要看 size 实测。
     * 完整推演与保险丝见 docs/architecture/语音开启-内存腾挪方案.md。 */
    const bool need_voice = !need_ble;

    stage("audio", audio_init());
    stage("photo", photo_init());
    /* V1.9 T35：配网覆盖页状态机。排在 photo 之后、不阻塞首帧；只订阅事件 +
     * 分配 480B PSRAM 固定表，不建任务。 */
    stage("wifisetup", app_wifisetup_init());

    if (need_voice) {
        stage("voice", voice_start());
    } else {
        APP_LOGI(TAG, "stage_skip", "name=voice reason=ble_boot(未绑定：蓝牙占位；尚无照片可找)");
    }

    /* ---- 7. 命令通道 / 升级 ---- */
    stage("mqtt", mqtt_start());
    stage("ota", ota_init());

    /* ---- 8. 遥测：60s 汇总实时性/稳定性指标（栈水位/heap/事件队列/音频水位/期限看门狗）
     * 排在 audio 之后：遥测要读 audio 的环水位与期限看门狗快照。失败只降级，不阻断。 */
    stage("telemetry", telemetry_start());

    APP_LOGI(TAG, "assembly_done", "uptime_ms=%u", app_core_uptime_ms());

    /* ---- 9. 首屏落在哪一页 ----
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
        /* 未绑定首屏 = 二维码页（用户不必先摸 SET）；只有 SN 取不到、载荷
         * 为空时才退回大字配网引导。判据与 EV_UI_SHOW_QR 完全一致 —— 两条
         * 入口必须共用同一条规则，否则「开机看到码」和「按 SET 看到的码」
         * 会出现不一致。已绑定态绝不进这个分支。 */
        app_state_t st;
        bool have_qr = false;
        if (app_state_get(&st) == APP_OK) {
            have_qr = st.qr_payload[0] != '\0';
        }
        const app_scene_id_t home = app_state_home_scene(false, have_qr);
        stage("home", display_show_scene(home));
        APP_LOGI(TAG, "home", "scene=%s(unpaired)",
                 have_qr ? "BIND_QR" : "NET_CONFIG");
    }

    APP_LOGI(TAG, "heap", "psram_free=%u internal_free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}
