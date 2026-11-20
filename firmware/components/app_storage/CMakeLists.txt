# app_storage：SD 挂载 + 缓存平面（索引 / 文件布局 / 淘汰执行）（开发文档 §1.2）
#
# cache_index / cache_fs 只用 libc（POSIX stdio），因此能在 host 上跑真实文件系统单测；
# 真正与 ESP-IDF 绑定的只有 app_storage.c 里 BSP 挂载那几十行。
idf_component_register(
    SRCS "app_storage.c" "cache_fs.c" "cache_index.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        esp_board_manager
        fatfs
        heap
        freertos
)
