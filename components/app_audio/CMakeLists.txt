idf_component_register(
    SRCS "app_audio.c"
    INCLUDE_DIRS "include"
    REQUIRES app_ui esp_common
    PRIV_REQUIRES app_types app_audio_codec app_store usbh esp-mosaico-bsp esp_driver_i2s
                  esp_timer freertos log heap)
target_link_libraries(${COMPONENT_LIB} PRIVATE m)
