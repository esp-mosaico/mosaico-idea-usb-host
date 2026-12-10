idf_component_register(
    SRCS "app_board.c"
    INCLUDE_DIRS "include"
    REQUIRES app_types esp_common
    PRIV_REQUIRES esp-mosaico-bsp esp_mosaico_app_recovery nvs_flash esp_timer esp_hw_support freertos log)
