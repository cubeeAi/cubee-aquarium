# 直接使用 ESP-IDF 自带的 SPI 和 ST7789 驱动。
idf_component_register(SRCS "lcd_color_test.c" PRIV_REQUIRES esp_lcd esp_driver_spi)
