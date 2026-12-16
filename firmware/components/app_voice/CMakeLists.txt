# app_voice：唤醒 + 上行音频（开发文档 §1.2）
# 唤醒一律用官方 ESP-SR 栈（AFE + WakeNet9），禁止自研。
#
# esp-sr 与 nvs_flash 放 PRIV_REQUIRES：afe_port.h 不暴露任何 esp-sr 类型，
# 依赖本组件的人也不需要链接语音模型。
idf_component_register(
    SRCS
        "app_voice.c"
        "afe_port.c"
        "aec_tuning.c"
        "voice_pcm.c"
        "voice_feed.c"
        "voice_sm.c"
        "voice_rec.c"
        "voice_query.c"
        "voice_uplink.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_audio
        app_net
        freertos
    PRIV_REQUIRES
        esp-sr
        nvs_flash
)
