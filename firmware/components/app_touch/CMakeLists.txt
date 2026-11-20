# app_touch：GT1151 触摸（开发文档 §1.2）
# 自带一个 LVGL indev：采样跟渲染定时器走，不额外建任务（任务表里没有 touch 一行）。
# touch_policy.c 是纯逻辑（无面板、无 RTOS、无 LVGL），host 单测 t_touch_policy 直接编它。
idf_component_register(
    SRCS "app_touch.c" "touch_policy.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        esp_board_manager
        esp_timer
        espressif__esp_lcd_touch
        espressif__esp_lvgl_port
        freertos
        lvgl__lvgl
)
