idf_component_register(
    SRCS "app_cam.c"
    INCLUDE_DIRS "include"
    REQUIRES app_ui esp_common
    PRIV_REQUIRES usbh app_jpeg app_pics app_store esp_timer freertos log heap)
