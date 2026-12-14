# app_wifisetup：设备端 Wi-Fi 配网覆盖页状态机（V1.9 T35）
#
# 分层：只允许 app_core + app_net。不得依赖 app_display / app_ui_model ——
# 场景与文案必须经 app_core 事件通道，否则会破坏 check_fw_layering.sh 的允许表。
# heap 用于 480B PSRAM 固定表（heap_caps_calloc）。
idf_component_register(
    SRCS "app_wifisetup.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_net
        esp_timer
        heap
)
