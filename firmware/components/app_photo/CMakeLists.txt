# app_photo：命令执行机（轮询→下载→落盘→上屏→ack）（开发文档 §1.2，技术方案 §4.8）
#
# 缓存索引已归 app_storage（它才是缓存的主人）：本域只读索引（命中判断）与钉住当前展示。
idf_component_register(
    SRCS "app_photo.c" "cmd_exec.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_storage
        app_net
        esp_http_client
        esp-tls
        heap
        freertos
)
