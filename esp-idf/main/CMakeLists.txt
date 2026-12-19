# 固件嵌入 Wi-Fi 配网页和 LCD 的珊瑚礁素材。
if(IDF_TARGET STREQUAL "esp32s3")
    set(lc3_sources "reef_motion.cpp")
    set(lc3_drivers esp_driver_i2c esp_driver_usb_serial_jtag)
endif()
idf_component_register(SRCS ${lc3_sources} "reef_view.cpp" "reef_setup_screen.cpp" "reef_ocean.cpp" "reef_raq.cpp" "reef_archive.cpp" "reef_pages.c" "reef_http.cpp" "reef_network.cpp" "reef_mqtt.cpp" "reef_scene.cpp" "reef_assets.cpp"
         "reef_farm.cpp" "reef_farm_codec.cpp" "reef_farm_state.cpp"
         "services/network_recovery.cpp" "services/mqtt_protocol.cpp" "services/bounded_json.c"
    PRIV_INCLUDE_DIRS "."
    PRIV_REQUIRES cubee_provisioning cubee_ota ${lc3_drivers} esp_lcd esp_driver_spi esp_driver_gpio esp_driver_uart esp_timer
                  esp_wifi esp_event esp_netif nvs_flash lwip mqtt json mbedtls
                  esp_app_format app_update esp_http_client spiffs
    EMBED_TXTFILES "ota_public.pem"
    EMBED_FILES "assets/setup_text.bin" "../factory-attributes.json")
idf_component_get_property(spiffs_dir spiffs COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${spiffs_dir}" "${spiffs_dir}/spiffs/src")
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=SPIFFS_mount")
set_source_files_properties(reef_view.cpp reef_ocean.cpp PROPERTIES COMPILE_OPTIONS "-O3")
spiffs_create_partition_image(spiffs "${CMAKE_CURRENT_LIST_DIR}/../factory")

# 仅维护镜像可带一份已压缩的原包。在 SPIFFS 连首个副本也放不下时提供断电恢复。
if(REEF_RECOVERY_PACKAGE)
    get_filename_component(recovery_id "${REEF_RECOVERY_PACKAGE}" NAME_WE)
    if(NOT recovery_id MATCHES "^[0-9]+$")
        message(FATAL_ERROR "Expected a numeric fish artifact ID")
    endif()
    target_add_binary_data(${COMPONENT_LIB} "${REEF_RECOVERY_PACKAGE}" BINARY RENAME_TO reef_recovery)
    set_property(SOURCE reef_scene.cpp APPEND PROPERTY COMPILE_DEFINITIONS REEF_RECOVERY_ID="${recovery_id}")
endif()
