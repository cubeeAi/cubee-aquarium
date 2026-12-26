# 组件依赖扫描在单独的 CMake 脚本中执行，和正式注册使用同一个模式。
set(reef_sources reef_view.cpp reef_ocean.cpp reef_fireworks.cpp reef_raq.cpp reef_archive.cpp
                 reef_pages.c reef_assets.cpp reef_farm_state.cpp)
set(reef_deps esp_lcd esp_driver_spi esp_driver_gpio esp_driver_uart esp_timer
              nvs_flash json spiffs)
if(IDF_TARGET STREQUAL "esp32c3" AND NOT "$ENV{REEF_MODE}" STREQUAL "local")
    message(FATAL_ERROR "ESP32-C3 supports local mode only")
endif()
if(IDF_TARGET STREQUAL "esp32s3" OR IDF_TARGET STREQUAL "esp32c3")
    list(APPEND reef_sources reef_motion.cpp)
    list(APPEND reef_deps esp_driver_i2c esp_driver_usb_serial_jtag)
endif()

if("$ENV{REEF_MODE}" STREQUAL "cubee")
    list(APPEND reef_sources reef_setup_screen.cpp reef_http.cpp reef_network.cpp
         reef_mqtt.cpp reef_scene.cpp reef_farm.cpp reef_farm_codec.cpp
         services/network_recovery.cpp services/mqtt_protocol.cpp services/bounded_json.c)
    list(APPEND reef_deps cubee_provisioning cubee_ota esp_wifi esp_event esp_netif lwip
         mqtt mbedtls esp_app_format app_update esp_http_client)
    set(reef_embed EMBED_TXTFILES "ota_public.pem"
                   EMBED_FILES "assets/setup_text.bin" "../factory-attributes.json")
endif()
idf_component_register(SRCS ${reef_sources}
    PRIV_INCLUDE_DIRS "."
    PRIV_REQUIRES ${reef_deps}
    ${reef_embed})

idf_component_get_property(spiffs_dir spiffs COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${spiffs_dir}" "${spiffs_dir}/spiffs/src")
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=SPIFFS_mount")
set_source_files_properties(reef_view.cpp reef_ocean.cpp reef_fireworks.cpp PROPERTIES COMPILE_OPTIONS "-O3")

if(REEF_MODE STREQUAL "local")
    # 只在构建目录打包，SPIFFS 和编译时的资源索引取自同一次生成。
    set(local_dir "${CMAKE_BINARY_DIR}/reef-local")
    idf_build_get_property(reef_python PYTHON)
    if(REEF_WEB)
        set(local_args --web)
    endif()
    add_custom_target(reef_local_assets
        COMMAND "${reef_python}" "${PROJECT_DIR}/../scripts/local_assets.py"
                "${REEF_LAYOUT}" "${local_dir}" ${local_args}
        BYPRODUCTS "${local_dir}/local_layout.h"
        VERBATIM)
    add_dependencies(${COMPONENT_LIB} reef_local_assets)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${local_dir}")
    target_sources(${COMPONENT_LIB} PRIVATE reef_local.cpp)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE REEF_LOCAL=1)
    if(REEF_WEB)
        target_sources(${COMPONENT_LIB} PRIVATE reef_usb.cpp)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE REEF_WEB=1)
    endif()
    spiffs_create_partition_image(spiffs "${local_dir}/packages" DEPENDS reef_local_assets)
else()
    spiffs_create_partition_image(spiffs "${CMAKE_CURRENT_LIST_DIR}/../factory")
endif()

# 仅维护镜像可带一份已压缩的原包。在 SPIFFS 连首个副本也放不下时提供断电恢复。
if(REEF_MODE STREQUAL "cubee" AND REEF_RECOVERY_PACKAGE)
    get_filename_component(recovery_id "${REEF_RECOVERY_PACKAGE}" NAME_WE)
    if(NOT recovery_id MATCHES "^[0-9]+$")
        message(FATAL_ERROR "Expected a numeric fish artifact ID")
    endif()
    target_add_binary_data(${COMPONENT_LIB} "${REEF_RECOVERY_PACKAGE}" BINARY RENAME_TO reef_recovery)
    set_property(SOURCE reef_scene.cpp APPEND PROPERTY COMPILE_DEFINITIONS REEF_RECOVERY_ID="${recovery_id}")
endif()
