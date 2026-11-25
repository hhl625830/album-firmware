# app_telemetry：60s 遥测摘要（开发文档 §2.5 / 技术方案 §4.2）
# 只读各域快照（栈水位 / heap / 事件队列 / 音频水位 / 期限看门狗），打一条结构化日志。
# 依赖 app_audio 的只读接口，反向无依赖（不引入环）。
idf_component_register(
    SRCS "telemetry.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_audio
        heap
        freertos
)
