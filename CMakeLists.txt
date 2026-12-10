cmake_minimum_required(VERSION 3.16)

# USB Host is a standalone ESP-IDF project. An esp-mosaico-vibe checkout supplies the framework
# (Recovery component, System Update packaging, GSP tools, ESP-Iris, and the BSP) and is only read,
# never modified. Point ESP_MOSAICO_VIBE at your checkout with -DESP_MOSAICO_VIBE=... or the
# environment variable; if unset, a sibling workspace checkout is checked as a convenience fallback.
if(NOT ESP_MOSAICO_VIBE AND DEFINED ENV{ESP_MOSAICO_VIBE})
    set(ESP_MOSAICO_VIBE "$ENV{ESP_MOSAICO_VIBE}")
endif()
if(NOT ESP_MOSAICO_VIBE)
    set(ESP_MOSAICO_VIBE "${CMAKE_CURRENT_LIST_DIR}/../../src/esp-mosaico-vibe")
endif()
get_filename_component(ESP_MOSAICO_VIBE "${ESP_MOSAICO_VIBE}" ABSOLUTE)
set(MOSAICO_UTILS_ROOT "${ESP_MOSAICO_VIBE}/submodule/esp-mosaico-utils")
set(MOSAICO_BSP_ROOT "${ESP_MOSAICO_VIBE}/submodule/esp-mosaico-bsp")
if(EXISTS "${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/mosaico_idf_project.cmake")
    set(MOSAICO_PROJECT_CMAKE "${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/mosaico_idf_project.cmake")
    set(MOSAICO_RECOVERY_DIR "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_app_recovery")
else()
    set(MOSAICO_PROJECT_CMAKE "${MOSAICO_UTILS_ROOT}/esp-mosaico-vibe-mode/cmake/mosaico_idf_project.cmake")
    set(MOSAICO_RECOVERY_DIR "${MOSAICO_UTILS_ROOT}/esp-mosaico-vibe-mode/components/esp_mosaico_app_recovery")
endif()
if(NOT EXISTS "${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/system_update.cmake" OR
   NOT EXISTS "${MOSAICO_PROJECT_CMAKE}" OR
   NOT EXISTS "${MOSAICO_BSP_ROOT}/components/esp-mosaico-bsp/idf_component.yml" OR
   NOT EXISTS "${MOSAICO_UTILS_ROOT}/ESP-Iris/components/esp_iris/idf_component.yml")
    message(FATAL_ERROR
        "ESP_MOSAICO_VIBE must point at an esp-mosaico-vibe checkout with its submodules: ${ESP_MOSAICO_VIBE}")
endif()
set(ESP_MOSAICO_VIBE "${ESP_MOSAICO_VIBE}" CACHE PATH "esp-mosaico-vibe checkout, used read-only" FORCE)
# main/idf_component.yml (override_path) reads it from the environment.
set(ENV{ESP_MOSAICO_VIBE} "${ESP_MOSAICO_VIBE}")

if(NOT SDKCONFIG)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
endif()
if(NOT SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
    set(usb_host_use_application_defaults TRUE)
endif()
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_compiler.cmake")
list(APPEND EXTRA_COMPONENT_DIRS
    "${MOSAICO_RECOVERY_DIR}"
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_gsp_bundle")
# Iris shares the primary UART console; USB/USJ/TCP transports are disabled.
# The declared UART profile does not reach pinned IDF's early dependency scan;
# see docs/uart-control.md for the unused USB wrapper in that graph.
set(ESP_IRIS_BUILD_PROFILE "uart" CACHE STRING "ESP-Iris dependency profile" FORCE)
include("${MOSAICO_PROJECT_CMAKE}")
if(usb_host_use_application_defaults)
    # Follow the framework's Recovery defaults so the bootloader log level fits the 24 KiB slot.
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.application.defaults")
endif()
project(usb_host VERSION 0.1.0)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/system_update.cmake")

# Register UI resources for native `idf.py flash` as well as System Update bundles.
esptool_py_flash_to_partition(flash "ui_apps" "${CMAKE_BINARY_DIR}/ui_apps.bin")
add_dependencies(flash gsp-ui-apps-image)
