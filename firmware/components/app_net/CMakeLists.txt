# app_net：Wi-Fi / HTTPS / 设备令牌 / 配对 / 时间同步（开发文档 §4.1）
#
# pair_flow.c 是纯逻辑（只用 libc），单独放在本组件而不是新开一个：
# 它描述的是"配对这件事的规则"，与 claim 请求同属一个域；规则和请求分开住，
# 早晚会出现"界面允许提交但请求层认为参数非法"这种口径分裂。
idf_component_register(
    SRCS "app_net.c" "net_retry.c" "pair_flow.c" "app_pair.c" "prov_http.c" "prov_dns.c" "http_slot.c" "wifi_ps_policy.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_core
        esp_http_client
        esp_http_server
        esp_app_format
        esp_wifi
        esp_netif
        esp_event
        esp_hw_support
        mbedtls
        nvs_flash
        heap
        freertos
        lwip
)
