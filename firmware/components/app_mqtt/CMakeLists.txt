# app_mqtt：命令加速器（开发文档 §1.2 / §4.4）
# 只依赖 app_core：它不联网、不解析命令、不 ack，只把「有命令」翻译成一个事件。
idf_component_register(
    SRCS "app_mqtt.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        freertos
)
