idf_component_register(
    SRCS "hid_parse.c" "usbh_core.c" "usbh_hid.c" "usbh_xinput.c" "usbh_midi.c" "usbh_uvc.c" "usbh_uvc_bulk.c" "usbh_uac.c"
         "usbh_msc.c" "usbh_pcm_diag.c" "usbh_ctd.c"
    INCLUDE_DIRS "include"
    REQUIRES app_types esp_common
    PRIV_REQUIRES usb usb_host_hid usb_host_uvc usb_host_uac usb_host_msc esp_hal_usb fatfs esp_timer log
                  freertos heap)
# The compatibility callback deliberately follows the pinned 2.6.0 private
# stream ABI. Keep the pin in this component's idf_component.yml when updating this code.
idf_component_get_property(uvc_component_dir espressif__usb_host_uvc COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${uvc_component_dir}/private_include" "${uvc_component_dir}/include/esp_private")
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=bulk_transfer_callback" "-Wl,--wrap=uvc_host_stream_control_probe"
    "-Wl,--wrap=usb_dwc_hal_chan_activate"
    # Pull the production wrapper from this archive without a C API caller.
    "-Wl,-u,__wrap_usb_dwc_hal_chan_activate")

# Compatibility sources and ABI pins belong to the reusable host component.
include("${CMAKE_CURRENT_LIST_DIR}/cmake/uac_open_fix.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/msc_bulk_timeout.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/hcd_ctd_pin.cmake")
