# app_core：任务表 + 事件总线 + 句柄池 + 运行态 + 命令闸门 + 错误码 + 日志
# （技术方案 §4.2 / 开发文档 §2.2 / §2.3）
# 允许依赖只有 ESP-IDF 基础组件，禁止出现任何 app_* 或第三方组件。
idf_component_register(
    SRCS "app_core.c" "app_task.c" "app_event.c" "app_ref.c" "app_json.c" "app_pair_text.c" "cmd_gate.c" "app_search.c"
         "app_search_pub.c" "app_cand.c" "cand_table.c" "cand_layout.c" "keypad.c" "provision.c"
         "app_buf.c" "ui_geom.c" "wifi_kbd.c" "night_policy.c"
         # V1.3 T04：display_config 纯解析 / app_key 4 键手势（均无 IDF 依赖）
         "display_config.c" "app_key.c"
    INCLUDE_DIRS "include"
    REQUIRES
        esp_common
        esp_system
        esp_timer
        esp_app_format
        log
        freertos
        heap
)
