# app_mqtt：命令加速器（开发文档 §1.2 / §4.4 / V1.5 §4.3）
# 依赖 app_core（事件/任务）+ app_net（base_url / 设备 ID / 令牌）+ mqtt（esp-mqtt）。
# 不解析命令、不 ack，只把「有命令」翻译成一个事件。
# app_net 只依赖 app_core，与 mqtt / esp-mqtt 无环。
idf_component_register(
    SRCS "app_mqtt.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_net
        mqtt
        freertos
)
