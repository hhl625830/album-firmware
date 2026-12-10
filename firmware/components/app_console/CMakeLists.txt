# app_console：开发用串口控制台（UART0）
# 只在 CONFIG_APP_DEV_CONSOLE=y 时有实际代码；关掉后只剩一个返回 NOT_SUPPORTED 的空实现，
# 这样装配顺序在两种构建下完全一致，不需要在 app_main 里写 #if。
idf_component_register(
    SRCS "app_console.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_audio
        app_net
        app_voice
        app_touch
        app_ble        # app_ble_drop_ack()：真机注入丢 ACK 验重传（仅控制台诊断）
        console
        esp_system
        freertos
)
