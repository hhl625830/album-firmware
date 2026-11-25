# app_audio：ES8389 + I2S 录音（开发文档 §1.2）
# 板级参数（MCLK 未接、slot 掩码、I2C 地址）一律取自 esp_board_manager 的 audio_adc 设备，
# 本组件不抄引脚，也不自己建 I2S 通道。
#
# audio_pcm.c 是纯逻辑翻译单元（不含任何 esp 头）：降混策略住在这里，host 单测
# `cc + ASan` 直接编译它，穷举三种取值 —— 这段是「两路平均会不会相消 / 负峰相加会不会
# 溢出」唯一能被自动化验证的地方。
idf_component_register(
    SRCS "app_audio.c" "audio_pcm.c" "audio_deadline.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        esp_board_manager
        espressif__esp_codec_dev
        esp_driver_i2s
        esp_driver_gpio
        esp_timer
        heap
        freertos
)
