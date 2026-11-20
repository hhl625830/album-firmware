# app_ui_model：事件 → 视图模型（开发文档 §1.2）
# 分层红线：禁止出现 app_net / app_mqtt（CI check_fw_layering.sh 强制）。
idf_component_register(
    SRCS "app_ui_model.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        freertos
)
