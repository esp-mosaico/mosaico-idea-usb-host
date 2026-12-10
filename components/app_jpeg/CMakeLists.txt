idf_component_register(SRCS "app_jpeg.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_jpeg esp_driver_ppa log freertos)
