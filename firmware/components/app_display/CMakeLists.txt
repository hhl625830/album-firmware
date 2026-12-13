# app_display：LVGL 渲染 + 场景切换（开发文档 §1.2）
# 分层红线：本组件禁止出现 app_net / app_mqtt（CI check_fw_layering.sh 强制）。
# disp_policy.c 是纯逻辑（不依赖 LVGL/FreeRTOS），host 单测直接编它。
# cand_layout.c 已迁 app_core：app_touch 只能依赖 app_core，几何是 display/touch 共享契约。
# app_display_ui.c 只碰 LVGL 控件，不碰 esp_lcd / board_manager：换屏不该改布局代码。
# fonts/ 是 lv_font_conv 按项目实际文案裁的字库（生成命令见 fonts/README.md）。
idf_component_register(
    SRCS
        "app_display.c"
        "app_display_ui.c"
        "photo_view.c"
        "disp_policy.c"
        # LVGL 的 custom 分配器：把 64KB 对象堆从内部 RAM 静态数组搬进 PSRAM。
        # 没有这个文件，开了 CONFIG_LV_USE_CUSTOM_MALLOC 会链接失败（9 个符号）。
        "lv_mem_psram.c"
        # Wi-Fi 状态图标（32×32 ARGB8888，白/灰两版）。曾经只在 app_display_ui.c 里
        # LV_IMAGE_DECLARE、却没进这个 SRCS —— 于是链接期找不到符号，界面退化成
        # 一个「网」字。图标资源必须在这里登记，否则「声明了」不等于「编进去了」。
        "icons/wifi_icon.c"
        # 未绑定时铺满屏幕的默认照片（768KB 常量，只读，不进 PSRAM）
        "icons/default_photo.c"
        "fonts/ui_font_20.c"
        "fonts/ui_font_28.c"
        "fonts/ui_font_48.c"
    # WHOLE_ARCHIVE 不是懒省事，是链接顺序的硬要求：lvgl 的 `lv_mem.c` 引用
    # `lv_malloc_core/lv_free_core/lv_realloc_core/lv_mem_monitor_core` 等 9 个符号，
    # 由本组件的 lv_mem_psram.c 提供。但链接命令里 libapp_display.a 排在
    # liblvgl__lvgl.a **之后**、且在 --start-group **之外**（实测 2026-12-10，
    # libapp_display@6168 vs start-group@11751），静态库单遍扫描不会回补，
    # 于是这 9 个符号 undefined。整库链接把变体一次消除。
    WHOLE_ARCHIVE
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_ui_model
        # 1Hz 熄屏节拍用非阻塞 als_poll_lux 取照度；不反向依赖 app_net。
        app_als
        # photo_view.c 只用 cache_load() 读已落盘的 L1：这是**本地只读**依赖，
        # 不是联网。红线仍是「渲染层不碰 app_net / app_mqtt」，见 check_fw_layering.sh。
        app_storage
        esp_board_manager
        esp_lcd
        esp_timer
        freertos
        heap
        lvgl__lvgl
        espressif__esp_lvgl_port
        espressif__esp_new_jpeg
)
