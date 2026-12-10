# Portable USB Host UI core (also compiled for the host by tools/build_host.sh).
file(GLOB APP_UI_SRCS "${CMAKE_CURRENT_LIST_DIR}/src/*.c" "${CMAKE_CURRENT_LIST_DIR}/generated/*.c")
idf_component_register(SRCS ${APP_UI_SRCS}
    INCLUDE_DIRS "include" "generated"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES app_types)
target_link_libraries(${COMPONENT_LIB} PRIVATE m)
