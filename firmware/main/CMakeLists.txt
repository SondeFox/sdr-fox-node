# SPDX-License-Identifier: MIT OR Apache-2.0
idf_component_register(
    SRCS "main.c" "engine.c" "rtltcp_server.c" "net.c" "http_ui.c" "settings.c"
         "sx127x.c" "fe_sx127x.c" "fe_testgen.c" "lr20xx.c" "fe_lr2021.c" "net_usb.c" "logbuf.c"
         "settings_rules.c" "ui_button.c" "ui.c" "ui_view.c" "ui_raster.c" "ui_fb.c" "ui_wifi.c"
         "ui_task.c" "oled.c" "battery.c" "pmu.c"
    INCLUDE_DIRS "."
    REQUIRES foxcore esp_driver_gpio esp_driver_spi esp_driver_gptimer esp_wifi esp_netif esp_event
             esp_http_server nvs_flash esp_timer lwip esp_driver_i2c esp_adc esp_app_format qrcodegen)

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
