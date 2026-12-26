#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <cinttypes>
#include <algorithm>

namespace {
// C3 只用 SPI2，屏线与 S3 相同。GPIO9 兼作 BOOT，复位时屏幕 DIN 不能拉低。
#if CONFIG_IDF_TARGET_ESP32C3
constexpr auto kPanelHost = SPI2_HOST;
#else
constexpr auto kPanelHost = SPI3_HOST;
#endif
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
constexpr int kPanelClock = 7, kPanelMosi = 9, kPanelReset = 4, kPanelDc = 5, kPanelCs = 6;
constexpr bool kPanelReverseAxes = false;
#elif CONFIG_IDF_TARGET_ESP32
constexpr int kPanelClock = 18, kPanelMosi = 23, kPanelReset = 26, kPanelDc = 25, kPanelCs = 27;
constexpr bool kPanelReverseAxes = true;
#else
#error "Unsupported aquarium board"
#endif

// 两块条带交替使用，单次仅提交一笔 DMA；CPU 可以同时绘制下一条。
DMA_ATTR uint16_t strips[2][m2::side * m2::band];
SemaphoreHandle_t done;
bool transferDone(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*, void*) {
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(done,&wake);
    return wake == pdTRUE;
}
esp_lcd_panel_handle_t startPanel() {
    done=xSemaphoreCreateBinary(); ESP_ERROR_CHECK(done ? ESP_OK : ESP_ERR_NO_MEM);
    spi_bus_config_t bus{}; bus.sclk_io_num=kPanelClock; bus.mosi_io_num=kPanelMosi; bus.miso_io_num=-1;
    bus.quadwp_io_num=-1; bus.quadhd_io_num=-1; bus.max_transfer_sz=sizeof(strips[0]);
    ESP_ERROR_CHECK(spi_bus_initialize(kPanelHost,&bus,SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_spi_config_t ioCfg{}; ioCfg.cs_gpio_num=kPanelCs; ioCfg.dc_gpio_num=kPanelDc;
    ioCfg.pclk_hz=26666666; ioCfg.trans_queue_depth=1; ioCfg.lcd_cmd_bits=8; ioCfg.lcd_param_bits=8;
    esp_lcd_panel_io_handle_t io{};
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(kPanelHost,&ioCfg,&io));
    const esp_lcd_panel_io_callbacks_t cb={transferDone};
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io,&cb,nullptr));
    esp_lcd_panel_dev_config_t cfg{}; cfg.reset_gpio_num=kPanelReset; cfg.rgb_ele_order=LCD_RGB_ELEMENT_ORDER_RGB;
    cfg.data_endian=LCD_RGB_DATA_ENDIAN_BIG; cfg.bits_per_pixel=16;
    esp_lcd_panel_handle_t lcd{}; ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io,&cfg,&lcd));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(lcd)); ESP_ERROR_CHECK(esp_lcd_panel_init(lcd));
    // LC3 相对经典板旋转 180°。ST7789 有 320 行，双轴反向时可视窗口从第 80 行开始。
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(lcd,kPanelReverseAxes,kPanelReverseAxes));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(lcd,0,kPanelReverseAxes ? 80 : 0));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(lcd,true));
    return lcd;
}
}
