idf_component_register(
    SRCS "app_pics.c"
    INCLUDE_DIRS "include"
    REQUIRES app_ui esp_common
    PRIV_REQUIRES app_jpeg app_types usbh esp_mm esp_timer freertos log heap)
target_link_libraries(${COMPONENT_LIB} PRIVATE m)
