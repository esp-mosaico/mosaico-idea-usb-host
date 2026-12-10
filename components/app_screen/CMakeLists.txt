idf_component_register(
    SRCS "app_screen.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES app_jpeg esp_iris esp_timer freertos log)
