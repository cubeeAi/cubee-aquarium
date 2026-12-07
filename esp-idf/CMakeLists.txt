cmake_minimum_required(VERSION 3.16)

# 与已验证的经典 ESP32 4 MB 板保持一致。
set(IDF_TARGET esp32)
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(pocket_reef_idf)
