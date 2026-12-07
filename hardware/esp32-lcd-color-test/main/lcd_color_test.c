#include <stdbool.h>
#include <stdint.h>

#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/*
 * 用纯色区分供电、SPI 和显示色序问题。按 ST7789 首测。
 * 屏幕电源和背光在板外接线，此程序仅驱动 SPI 和复位信号。
 */
enum {
    LCD_PIN_SCLK = 18,  // 屏幕 SCL / SCK
    LCD_PIN_MOSI = 23,  // 屏幕 SDA / DIN
    LCD_PIN_RST = 26,   // 屏幕 RES / RST
    LCD_PIN_DC = 25,    // 屏幕 DC / A0
    LCD_PIN_CS = 27,    // 屏幕 CS
    LCD_SPI_HZ = 8 * 1000 * 1000,  // 首测使用较低时钟，便于用杜邦线联接。
    LCD_WIDTH = 240,
    LCD_GRAM_HEIGHT = 320,   // 覆盖控制器整块显存，包含 240×240 模组可能采用的行偏移。
    LCD_STRIP_ROWS = 16,     // 分条发送，避免分配全屏缓冲或依赖 PSRAM。
};

/* SPI DMA 读取期间缓冲必须保持有效。每条传输完成后才能填入下一种颜色。 */
DMA_ATTR static uint8_t lcd_strip[LCD_WIDTH * LCD_STRIP_ROWS * 2];
static const char *const TAG = "lcd_color_test";

/* 一项对应一帧纯色及串口标记，便于现场核对先后顺序。 */
typedef struct {
    uint16_t rgb565;  // RGB565 色值，写入缓冲时高字节在前。
    const char *name; // 串口中与屏幕颜色对应的名称。
} lcd_test_color_t;

/*
 * SPI 完成回调位于中断上下文，只通知发送任务。
 * 返回值让驱动知道是否应切换到被唤醒的任务。
 */
static bool lcd_color_done(esp_lcd_panel_io_handle_t io,
                           esp_lcd_panel_io_event_data_t *event,
                           void *context)
{
    (void)io;
    (void)event;
    BaseType_t task_woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)context, &task_woken);
    return task_woken == pdTRUE;
}

/*
 * 初始化专用 SPI 总线和面板。返回的句柄由 app_main 持有到设备重启，
 * 完成信号量与面板使用同样的生命周期。
 */
static esp_lcd_panel_handle_t lcd_init(SemaphoreHandle_t transfer_done)
{
    const spi_bus_config_t bus = {
        .sclk_io_num = LCD_PIN_SCLK,
        .mosi_io_num = LCD_PIN_MOSI,
        .miso_io_num = -1,  // 纯色测试只写屏。
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = sizeof(lcd_strip),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO));

    const esp_lcd_panel_io_spi_config_t bus_io = {
        .cs_gpio_num = LCD_PIN_CS,
        .dc_gpio_num = LCD_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_SPI_HZ,
        .trans_queue_depth = 1,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &bus_io, &io));

    // 在第一次发送像素前登记完成回调，命令传输不会发出像素完成信号。
    const esp_lcd_panel_io_callbacks_t callbacks = {
        .on_color_trans_done = lcd_color_done,
    };
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io, &callbacks, transfer_done));

    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = LCD_PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .data_endian = LCD_RGB_DATA_ENDIAN_BIG,
        .bits_per_pixel = 16,
    };
    esp_lcd_panel_handle_t panel = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_config, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));

    // 常见 ST7789 IPS 模组用 INVON 驱动玻璃，测试仍以实物显示为准。
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
    return panel;
}

/*
 * 用相同缓冲写完每一条。draw_bitmap 只提交异步事务，
 * 等到对应中断完成才返回或继续，超时后停止测试并保留错误日志。
 */
static void lcd_show_color(esp_lcd_panel_handle_t panel, SemaphoreHandle_t transfer_done,
                           uint16_t rgb565)
{
    for (size_t i = 0; i < sizeof(lcd_strip); i += 2) {
        lcd_strip[i] = (uint8_t)(rgb565 >> 8);
        lcd_strip[i + 1] = (uint8_t)rgb565;
    }
    for (int y = 0; y < LCD_GRAM_HEIGHT; y += LCD_STRIP_ROWS) {
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y, LCD_WIDTH,
                                                 y + LCD_STRIP_ROWS, lcd_strip));
        if (xSemaphoreTake(transfer_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ESP_LOGE(TAG, "SPI transfer timed out at row %d", y);
            ESP_ERROR_CHECK(ESP_ERR_TIMEOUT);
        }
    }
}

/*
 * 上电后循环红、绿、蓝、白、黑，每色停留两秒。
 * 串口日志只证明程序发送了颜色，屏幕是否显示由现场观察确认。
 */
void app_main(void)
{
    static const lcd_test_color_t colors[] = {
        {0xF800, "RED"},
        {0x07E0, "GREEN"},
        {0x001F, "BLUE"},
        {0xFFFF, "WHITE"},
        {0x0000, "BLACK"},
    };

    SemaphoreHandle_t transfer_done = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(transfer_done == NULL ? ESP_ERR_NO_MEM : ESP_OK);
    esp_lcd_panel_handle_t panel = lcd_init(transfer_done);

    ESP_LOGI(TAG, "ST7789 SPI test: SCK=18 MOSI=23 RST=26 DC=25 CS=27");
    for (;;) {
        for (size_t i = 0; i < sizeof(colors) / sizeof(colors[0]); ++i) {
            lcd_show_color(panel, transfer_done, colors[i].rgb565);
            ESP_LOGI(TAG, "Color sent: %s", colors[i].name);
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }
}
