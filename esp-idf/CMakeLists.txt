cmake_minimum_required(VERSION 3.16)

# 与已验证的经典 ESP32 4 MB 板保持一致。
set(IDF_TARGET esp32)
set(COMPONENTS main)
# 使用可比较的固件版本供应用描述和 Cubee versionInfo 共用。
set(PROJECT_VER "0.1.1")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(cubee_aquarium)
