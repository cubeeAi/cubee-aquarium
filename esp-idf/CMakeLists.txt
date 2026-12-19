cmake_minimum_required(VERSION 3.16)

# 旧构建默认保持经典 ESP32。LC3 通过独立构建目录显式选择 esp32s3。
if(NOT DEFINED IDF_TARGET AND NOT DEFINED ENV{IDF_TARGET})
    set(IDF_TARGET esp32)
endif()
set(COMPONENTS main)
# 使用可比较的固件版本供应用描述和 Cubee versionInfo 共用。
set(PROJECT_VER "0.1.1")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# 两种芯片分别锁定解析结果，切换目标不改写另一份锁文件。
idf_build_set_property(DEPENDENCIES_LOCK "dependencies.lock.${IDF_TARGET}")
project(cubee_aquarium)

# SPIFFS 仍负责锁和页迁移，分区读取直接使用缓存映射。
idf_component_get_property(reef_spiffs spiffs COMPONENT_DIR)
set_property(SOURCE "${reef_spiffs}/spiffs_api.c" DIRECTORY "${reef_spiffs}"
             APPEND PROPERTY COMPILE_DEFINITIONS esp_partition_read=reef_spiffs_read)

# 仅为本项目的 SPIFFS 回收器指定权重，保留 SDK 源文件及磁盘格式。
set_property(SOURCE "${reef_spiffs}/spiffs/src/spiffs_gc.c" DIRECTORY "${reef_spiffs}"
             APPEND PROPERTY COMPILE_OPTIONS "-include" "${CMAKE_CURRENT_SOURCE_DIR}/main/reef_spiffs_gc.h")
