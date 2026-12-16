# app_audio：ES8389 + I2S 录音（开发文档 §1.2）
# 板级参数（MCLK 未接、slot 掩码、I2C 地址）一律取自 esp_board_manager 的 audio_adc 设备，
# 本组件不抄引脚，也不自己建 I2S 通道。
#
# audio_pcm.c / audio_tone.c 是纯逻辑翻译单元（不含任何 esp 头）：降混策略与播放侧
# 交织/正弦生成住在这里，host 单测 `cc + ASan` 直接编译它们 —— 这是「两路平均会不会
# 相消 / 负峰相加会不会溢出 / 尾帧补零与跨帧相位连续」唯一能被自动化验证的地方。
#
# app_audio.c 现在同时接采集（audio_adc）与播放（audio_dac，BSP 同一颗 ES8389 的
# 另一个设备实例）：先关麦再出声，详见 app_audio.c 文件头。
idf_component_register(
    SRCS "app_audio.c" "audio_pcm.c" "audio_tone.c" "audio_deadline.c"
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
