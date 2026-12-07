cmake_minimum_required(VERSION 3.16)

# 固定为经典 ESP32，避免误用 ESP32-S3 的构建缓存或镜像。
set(IDF_TARGET esp32)
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32_lcd_color_test)
