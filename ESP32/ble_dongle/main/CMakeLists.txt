# peer.c/esp_central.h 拷自 IDF examples/.../common/nimble_central_utils (服务发现回调链);
# 不拷 misc.c —— 全是调试打印函数, 本工程不用
idf_component_register(SRCS "main.c" "peer.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES bt nvs_flash esp_driver_uart)
