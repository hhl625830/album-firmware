#
# main — 只做装配（开发文档 §1.1）：这里的代码量增长即架构劣化的信号。
#
# 依赖边界：main 可以依赖所有 app_*；任何 app_* 不得依赖 main。
#
idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES
        app_core
        app_storage
        app_console
        app_touch
        app_ui_model
        app_display
        app_net
        app_ble
        app_audio
        app_voice
        app_photo
        app_mqtt
        app_ota
        app_telemetry
        app_wifisetup
        app_als
        nvs_flash
        esp_timer
        esp_hw_support
        esp_system
        spi_flash
        esp_psram
        log
        freertos
        heap
        esp_common
        esp_board_manager
        button
)
