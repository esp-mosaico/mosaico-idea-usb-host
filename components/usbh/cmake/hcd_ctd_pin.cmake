# The owned linker wrapper follows this exact S31 HAL/LL/HCD ABI and contract.
# Shared ESP-IDF and managed dependencies remain read-only.
if(CONFIG_IDF_TARGET_ESP32S31)
    idf_component_get_property(app_ctd_usb_dir espressif__usb COMPONENT_DIR)
    function(app_ctd_check path expected)
        file(SHA256 "${path}" actual)
        if(NOT actual STREQUAL expected)
            message(FATAL_ERROR "Unreviewed S31 ISO CTD input: ${path} (${actual})")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
    endfunction()
    app_ctd_check("${IDF_PATH}/components/esp_hal_usb/usb_dwc_hal.c"
        "e0b24c9e1f9753ca70301d18cc69b114f79f939f680dfcfd0a96fbb75e5966f5")
    app_ctd_check("${IDF_PATH}/components/esp_hal_usb/esp32s31/include/hal/usb_dwc_ll.h"
        "df2c0d8be2b6e7588dfc0a6517b1893d8563016dbb863a5e89b412ddffa002d7")
    app_ctd_check("${IDF_PATH}/components/esp_hal_usb/include/hal/usb_dwc_hal.h"
        "4cfeba433a08ef1621ac71d39c732f63a5496c93784d420433d217b621d13d7f")
    app_ctd_check("${app_ctd_usb_dir}/src/hcd_dwc.c"
        "f7be5cff2be70176baab93e1b4e643e1d5bd3cd56383f01cc79392c76c5adc15")
endif()
