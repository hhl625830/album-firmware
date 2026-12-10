# app_ble：BLE 配网与配对通道（GATT 从机）
#
# 分层：只能依赖 app_core（事件/运行态）与 app_net（凭据切网、SN）。
# BLE 不直接碰 Wi-Fi 驱动、不碰 LVGL、不发 HTTP —— 它只是"另一块键盘和另一张表单"。
# 这条边界让「蓝牙配的网连不上」这类问题不可能发生：切网走的是同一条 prov_apply_and_switch。
idf_component_register(
    SRCS "cred_body.c" "ble_frag.c" "app_ble.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        app_net
        # NimBLE 的设备头（host/ble_hs.h、nimble/nimble_port.h ...）由 IDF 的 bt 组件
        # 统一对外暴露（bt/CMakeLists.txt 把 host/nimble 的 include 并进 include_dirs）。
        # 单独写 `nimble` 会报 unknown name —— 那是 ESP-IDF 5.0 之前的写法。
        bt
        esp_app_format
        log
        freertos
)
