idf_component_register(
    SRCS "app_net.c"
    INCLUDE_DIRS "include"
    REQUIRES app_types esp_common
    PRIV_REQUIRES esp_mosaico_app_recovery esp_iris esp_wifi esp_netif esp_event mdns nvs_flash
                  esp_timer esp_hw_support freertos log heap)
