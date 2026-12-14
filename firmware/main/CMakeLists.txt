# SPDX-License-Identifier: Apache-2.0
idf_component_register(
    SRCS "main.c" "engine.c" "rtltcp_server.c" "net.c" "http_ui.c" "settings.c"
         "sx127x.c" "fe_sx127x.c" "fe_testgen.c" "lr20xx.c" "fe_lr2021.c" "net_usb.c" "logbuf.c"
         "settings_rules.c" "ui_button.c" "ui.c" "ui_view.c" "ui_raster.c" "ui_fb.c" "ui_wifi.c"
         "ui_task.c" "oled.c" "battery.c" "pmu.c" "memstat.c"
    INCLUDE_DIRS "."
    REQUIRES foxcore esp_driver_gpio esp_driver_spi esp_driver_gptimer esp_wifi esp_netif esp_event
             esp_http_server nvs_flash esp_timer lwip esp_driver_i2c esp_adc esp_app_format qrcodegen
             esp_http_client esp-tls mbedtls esp_driver_uart spiffs)

# Board selection that also works for plain CMake/idf.py builds:
#   idf.py -DFOXNODE_BOARD=HELTEC_V2 build   (or menuconfig -> SDR-FOX node -> Board)
# Test aid: idf.py -DFOXNODE_DEFAULT_CENTER_HZ=906875000 build (listen there with no client)
if(FOXNODE_DEFAULT_CENTER_HZ)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FOXNODE_DEFAULT_CENTER_HZ=${FOXNODE_DEFAULT_CENTER_HZ}u)
endif()
if(FOXNODE_BOARD)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FOXNODE_BOARD_${FOXNODE_BOARD})
endif()

# Tracker mode (tracker.h). Requirements are fixed before cache variables are
# visible, so libsonde is linked here rather than through REQUIRES; its
# component name is its directory's name.
if(FOXNODE_LIBSONDE_DIR)
    # ... of the normalised path, as ESP-IDF takes it (a trailing slash would
    # otherwise give an empty name).
    get_filename_component(libsonde_abs "${FOXNODE_LIBSONDE_DIR}" ABSOLUTE)
    get_filename_component(libsonde_name "${libsonde_abs}" NAME)
    idf_component_get_property(libsonde_lib ${libsonde_name} COMPONENT_LIB)
    target_sources(${COMPONENT_LIB} PRIVATE "tracker.cpp")
    target_link_libraries(${COMPONENT_LIB} PRIVATE ${libsonde_lib})
else()
    target_sources(${COMPONENT_LIB} PRIVATE "tracker_stub.c")
endif()

# SondeHub upload (sondehub.h) and the GPS (gnss.h): with libsonde_app, linked
# the same way.
if(FOXNODE_LIBSONDE_APP_DIR)
    idf_component_get_property(libsonde_app_lib libsonde_app COMPONENT_LIB)
    # gnss.cpp is empty on a board without a GNSS connection (board.h), and
    # gnss_stub.c is empty where gnss.cpp is not.
    target_sources(${COMPONENT_LIB} PRIVATE "sondehub.cpp" "sondehub_record.cpp" "gnss.cpp" "gnss_stub.c")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FOXNODE_HAVE_LIBSONDE_APP=1)
    # SondeHub's Amateur service (Horus Binary, RTTY) is in the library only
    # from late 2026 on; with an older one the node uploads radiosondes alone.
    file(STRINGS "${FOXNODE_LIBSONDE_APP_DIR}/include/sonde_app/sondehub_http.h" foxnode_amateur_path
         REGEX "kPathAmateurTelemetry")
    if(foxnode_amateur_path)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE FOXNODE_SONDEHUB_AMATEUR=1)
    else()
        message(STATUS "SondeHub upload: this libsonde_app has no Amateur service (radiosondes only)")
    endif()
    target_link_libraries(${COMPONENT_LIB} PRIVATE ${libsonde_app_lib})
    if(FOXNODE_SONDEHUB_NAME)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE "FOXNODE_SONDEHUB_NAME=\"${FOXNODE_SONDEHUB_NAME}\"")
    endif()
    # Whether this is a release, decided at every build and not only when
    # this runs (tools/sondehub_version.py): now, so the header is there for
    # the first compile, and again by a target that every build runs.
    idf_build_get_property(foxnode_python PYTHON)
    set(foxnode_version_cmd ${foxnode_python} "${CMAKE_CURRENT_LIST_DIR}/../tools/sondehub_version.py"
        "${CMAKE_BINARY_DIR}/foxnode_gen/sondehub_version.h" "${CMAKE_CURRENT_LIST_DIR}/.."
        "${FOXNODE_LIBSONDE_DIR}" "${FOXNODE_SONDEHUB_VERSION}")
    execute_process(COMMAND ${foxnode_version_cmd} OUTPUT_VARIABLE foxnode_version_says
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    message(STATUS "${foxnode_version_says}")
    add_custom_target(foxnode_sondehub_version ALL COMMAND ${foxnode_version_cmd}
                      BYPRODUCTS "${CMAKE_BINARY_DIR}/foxnode_gen/sondehub_version.h" VERBATIM)
    add_dependencies(${COMPONENT_LIB} foxnode_sondehub_version)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_BINARY_DIR}/foxnode_gen")
    if(FOXNODE_SONDEHUB_TYPES)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE "FOXNODE_SONDEHUB_TYPES=\"${FOXNODE_SONDEHUB_TYPES}\"")
    endif()
    if(FOXNODE_SONDEHUB_MOCK)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE "FOXNODE_SONDEHUB_MOCK=\"${FOXNODE_SONDEHUB_MOCK}\"")
        # ... with the on-device replay of SondeFox's golden vectors, read by
        # the library's own test header.
        target_sources(${COMPONENT_LIB} PRIVATE "sondehub_selftest.cpp")
        target_include_directories(${COMPONENT_LIB} PRIVATE "${FOXNODE_LIBSONDE_APP_DIR}/tests")
    endif()
else()
    target_sources(${COMPONENT_LIB} PRIVATE "sondehub_stub.c" "gnss_stub.c")
endif()
