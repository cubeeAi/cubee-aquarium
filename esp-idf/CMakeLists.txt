cmake_minimum_required(VERSION 3.16)

# 与已验证的经典 ESP32 4 MB 板保持一致。
set(IDF_TARGET esp32)
set(COMPONENTS main)
# 使用可比较的固件版本供应用描述和 Cubee versionInfo 共用。
set(PROJECT_VER "0.1.1")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(cubee_aquarium)

# SPIFFS 仍负责锁和页迁移，分区读取直接使用缓存映射。
idf_component_get_property(reef_spiffs spiffs COMPONENT_DIR)
set_property(SOURCE "${reef_spiffs}/spiffs_api.c" DIRECTORY "${reef_spiffs}"
             APPEND PROPERTY COMPILE_DEFINITIONS esp_partition_read=reef_spiffs_read)
