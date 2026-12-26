cmake_minimum_required(VERSION 3.16)

# 旧构建默认保持经典 ESP32。LC3 通过独立构建目录显式选择 esp32s3。
if(NOT DEFINED IDF_TARGET AND NOT DEFINED ENV{IDF_TARGET})
    set(IDF_TARGET esp32)
endif()
# 直接使用 idf.py 时同样默认本地版。禁用组件管理器只作用于本次配置，
# 干净检出无需下载配网、OTA 等联网组件。
set(REEF_MODE "local" CACHE STRING "local or cubee")
if(REEF_MODE STREQUAL "local")
    set(ENV{IDF_COMPONENT_MANAGER} 0)
    if(REEF_WEB)
        set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.web")
    endif()
    set(REEF_LAYOUT "${CMAKE_CURRENT_SOURCE_DIR}/local.json" CACHE FILEPATH "Local aquarium layout")
elseif(REEF_MODE STREQUAL "cubee")
    if(REEF_WEB)
        message(FATAL_ERROR "Web USB layout is for offline boards only")
    endif()
    # 本地构建不加载 lwIP，不能把联网专用的 Kconfig 项放进通用默认值。
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.cubee")
else()
    message(FATAL_ERROR "REEF_MODE must be local or cubee")
endif()
set(ENV{REEF_MODE} "${REEF_MODE}")
message(STATUS "Aquarium mode: ${REEF_MODE}")
set(COMPONENTS main)
# 使用可比较的固件版本供应用描述和 Cubee versionInfo 共用。
set(PROJECT_VER "0.1.11")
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
