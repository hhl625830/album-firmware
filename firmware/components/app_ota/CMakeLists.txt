# app_ota：双槽升级（开发文档 §1.2 / §4.2 manifest）
#
# ota_manifest.c / ota_sm.c 是纯逻辑（不依赖 ESP-IDF），host 单测 t_ota 直接编它们；
# app_ota.c 只做端口实现（HTTP 取分片、esp_ota 写槽、NVS 待确认标记）。
idf_component_register(
    SRCS "app_ota.c" "ota_manifest.c" "ota_sm.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_net
        app_update
        esp_app_format
        esp_partition
        mbedtls
        nvs_flash
        freertos
)
