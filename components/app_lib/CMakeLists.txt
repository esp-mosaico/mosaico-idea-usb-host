idf_component_register(
    SRCS "app_lib.c"
    INCLUDE_DIRS "include"
    REQUIRES app_ui esp_common
    PRIV_REQUIRES app_types app_store app_pics app_jpeg app_audio_codec app_audio usbh
                  esp_timer freertos log heap)
