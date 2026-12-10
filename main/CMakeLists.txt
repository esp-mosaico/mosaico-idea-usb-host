idf_component_register(
    SRCS "main.c" "app_gsp.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES app_display app_audio app_board app_cam app_lib app_net app_pics app_screen
                  app_store app_types app_ui usbh esp-gsp esp_iris esp_mosaico_app_recovery
                  esp_mosaico_gsp_bundle nvs_flash esp_timer esp_app_format usb log freertos heap)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB} "../ui/main.json")
