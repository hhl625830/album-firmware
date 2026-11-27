# app_als：TSL2591 环境光传感（复用板级 i2c_master 总线，地址 0x29）
# als_policy.c 是纯逻辑（无 I2C / 无 RTOS / 无 ESP-IDF），host 单测 t_als_policy 直接编它。
idf_component_register(
    SRCS "app_als.c" "als_policy.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        esp_board_manager
        esp_driver_i2c
        freertos
)
