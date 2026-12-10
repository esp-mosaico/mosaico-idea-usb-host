# UAC 1.5.0 needs safe open-error cleanup, HS interval pacing and queue duration.
# Keep the dependency read-only; compile one checked, project-local source.
idf_component_get_property(app_uac_dir espressif__usb_host_uac COMPONENT_DIR)
idf_component_get_property(app_uac_lib espressif__usb_host_uac COMPONENT_LIB)
idf_component_get_property(app_uac_usb_dir espressif__usb COMPONENT_DIR)
idf_build_get_property(app_uac_python PYTHON)
set(app_uac_input "${app_uac_dir}/uac_host.c")
set(app_uac_hcd_input "${app_uac_usb_dir}/src/hcd_dwc.c")
set(app_uac_script "${CMAKE_CURRENT_LIST_DIR}/../tools/patch_uac_cleanup.py")
set(app_uac_hs_script "${CMAKE_CURRENT_LIST_DIR}/../tools/patch_uac_hs.py")
set(app_uac_cleanup "${CMAKE_CURRENT_BINARY_DIR}/usb_fixes/uac_host_cleanup.c")
set(app_uac_output "${CMAKE_CURRENT_BINARY_DIR}/usb_fixes/uac_host.c")
execute_process(COMMAND "${app_uac_python}" "${app_uac_script}" "${app_uac_input}" "${app_uac_cleanup}"
    RESULT_VARIABLE app_uac_result ERROR_VARIABLE app_uac_error)
if(NOT app_uac_result EQUAL 0)
    message(FATAL_ERROR "UAC open cleanup patch failed: ${app_uac_error}")
endif()
execute_process(COMMAND "${app_uac_python}" "${app_uac_hs_script}" "${app_uac_cleanup}" "${app_uac_output}"
    --hcd-source "${app_uac_hcd_input}"
    RESULT_VARIABLE app_uac_hs_result ERROR_VARIABLE app_uac_hs_error)
if(NOT app_uac_hs_result EQUAL 0)
    message(FATAL_ERROR "UAC HS timing/queue patch failed: ${app_uac_hs_error}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${app_uac_input}" "${app_uac_hcd_input}" "${app_uac_script}" "${app_uac_hs_script}")
get_target_property(app_uac_sources ${app_uac_lib} SOURCES)
set(app_uac_replaced FALSE)
foreach(app_uac_source IN LISTS app_uac_sources)
    get_filename_component(app_uac_name "${app_uac_source}" NAME)
    if(app_uac_name STREQUAL "uac_host.c")
        list(REMOVE_ITEM app_uac_sources "${app_uac_source}")
        set(app_uac_replaced TRUE)
    endif()
endforeach()
if(NOT app_uac_replaced)
    message(FATAL_ERROR "UAC dependency no longer compiles uac_host.c; review the local patch")
endif()
list(APPEND app_uac_sources "${app_uac_output}")
set_property(TARGET ${app_uac_lib} PROPERTY SOURCES "${app_uac_sources}")

# Private project-only completed-OUT snapshot hooks.
target_include_directories(${app_uac_lib} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../include")
