#include "reef_lcd.h"

#include <array>
#include <cstdlib>
#include <cstring>

#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace {
constexpr int kRows = 16;
static_assert(H % kRows == 0);
DMA_ATTR uint8_t strip[W * kRows * 2];
SemaphoreHandle_t completed = nullptr;

/** DMA 中断只通知绘制任务，像素缓冲在信号到达前保持不变。 */
bool colorDone(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t *, void *arg) {
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(arg), &woken);
  return woken == pdTRUE;
}

/**
 * 数值取自上游 Glyphs.js 中随项目发布的 Adafruit 5×7 字形子集。
 * 许可见 AquariumHome/Adafruit-GFX-font-license.txt。
 */
using Glyph = std::array<uint8_t, 5>;
Glyph findGlyph(char c) {
  switch (c) {
    case '.': return {0, 0, 96, 96, 0};
    case '-': return {8, 8, 8, 8, 8};
    case '_': return {64, 64, 64, 64, 64};
    case '(': return {0, 28, 34, 65, 0};
    case ')': return {0, 65, 34, 28, 0};
    case '~': return {2, 1, 2, 4, 2};
    case 'Y': return {3, 4, 120, 4, 3};
    case 'o': return {56, 68, 68, 68, 56};
    case '<': return {0, 8, 20, 34, 65};
    case '>': return {0, 65, 34, 20, 8};
    default: return {};
  }
}
} // namespace

void ReefLcd::init() {
  completed = xSemaphoreCreateBinary();
  ESP_ERROR_CHECK(completed ? ESP_OK : ESP_ERR_NO_MEM);
  spi_bus_config_t bus = {};
  bus.sclk_io_num = 18;
  bus.mosi_io_num = 23;
  bus.miso_io_num = -1;
  bus.quadwp_io_num = -1;
  bus.quadhd_io_num = -1;
  bus.max_transfer_sz = sizeof(strip);
  ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO));

  esp_lcd_panel_io_spi_config_t busIo = {};
  busIo.cs_gpio_num = 27;
  busIo.dc_gpio_num = 25;
  busIo.spi_mode = 0;
  busIo.pclk_hz = 8000000;
  busIo.trans_queue_depth = 1;
  busIo.lcd_cmd_bits = 8;
  busIo.lcd_param_bits = 8;
  esp_lcd_panel_io_handle_t io = nullptr;
  ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &busIo, &io));
  const esp_lcd_panel_io_callbacks_t callbacks = {colorDone};
  ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io, &callbacks, completed));

  esp_lcd_panel_dev_config_t panel = {};
  panel.reset_gpio_num = 26;
  panel.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
  panel.data_endian = LCD_RGB_DATA_ENDIAN_BIG;
  panel.bits_per_pixel = 16;
  ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel, &panel_));
  ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
  ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));

  // 对应上一版的 ST7789 rotation=0：双轴镜像，显存纵向偏移 80。
  ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, true, true));
  ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_, 0, 80));
  ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, true));
  fillScreen(BLACK);
  push();
  ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));
}

uint8_t ReefLcd::colorIndex(uint16_t color) {
  for (int i = 0; i < colors_; ++i) {
    if (palette_[i] == color) return i;
  }
  // 原场景只有少量离散颜色。满表时裁掉超出的颜色，避免索引越界。
  if (colors_ == 256) return 0;
  palette_[colors_] = color;
  return colors_++;
}

void ReefLcd::fillScreen(uint16_t color) {
  palette_[0] = color;
  colors_ = 1;
  std::memset(pixels_, 0, sizeof pixels_);
}

void ReefLcd::push() {
  // 一条 DMA 输出结束后才复用 RGB565 转换缓冲，传输超时会报告失败。
  for (int y = 0; y < H; y += kRows) {
    for (int i = 0; i < W * kRows; ++i) {
      const uint16_t c = palette_[pixels_[y * W + i]];
      strip[2 * i] = static_cast<uint8_t>(c >> 8);
      strip[2 * i + 1] = static_cast<uint8_t>(c);
    }
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel_, 0, y, W, y + kRows, strip));
    ESP_ERROR_CHECK(xSemaphoreTake(completed, pdMS_TO_TICKS(1000)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT);
  }
}

void ReefLcd::drawPixel(int x, int y, uint16_t color) {
  if (x >= 0 && x < W && y >= 0 && y < H) pixels_[y * W + x] = colorIndex(color);
}

void ReefLcd::drawLine(int x0, int y0, int x1, int y1, uint16_t color) {
  // 与上游 GFX 同样从长轴扫描，绘制整数坐标连线。
  bool steep = std::abs(y1 - y0) > std::abs(x1 - x0);
  if (steep) { std::swap(x0, y0); std::swap(x1, y1); }
  if (x0 > x1) { std::swap(x0, x1); std::swap(y0, y1); }
  int dx = x1 - x0, dy = std::abs(y1 - y0), err = dx / 2, step = y0 < y1 ? 1 : -1;
  for (; x0 <= x1; ++x0) {
    if (steep) drawPixel(y0, x0, color);
    else drawPixel(x0, y0, color);
    err -= dy;
    if (err < 0) { y0 += step; err += dx; }
  }
}

void ReefLcd::drawCircle(int x, int y, int r, uint16_t color) {
  // 中点画圆算法，保留小气泡在各个半径上的像素形状。
  int xx = 0, yy = r, err = 1 - r;
  drawPixel(x, y + r, color);
  drawPixel(x, y - r, color);
  drawPixel(x + r, y, color);
  drawPixel(x - r, y, color);
  while (xx < yy) {
    if (err >= 0) { --yy; err -= 2 * yy; }
    ++xx;
    err += 2 * xx + 1;
    for (int sx : {-1, 1}) for (int sy : {-1, 1}) {
      drawPixel(x + sx * xx, y + sy * yy, color);
      drawPixel(x + sx * yy, y + sy * xx, color);
    }
  }
}

void ReefLcd::write(char c) {
  const auto glyph = findGlyph(c);
  for (int gx = 0; gx < 5; ++gx) for (int gy = 0; gy < 8; ++gy) {
    if (!(glyph[gx] & (1U << gy))) continue;
    for (int dx = 0; dx < scale_; ++dx) for (int dy = 0; dy < scale_; ++dy)
      drawPixel(x_ + gx * scale_ + dx, y_ + gy * scale_ + dy, ink_);
  }
  x_ += 6 * scale_;
}

void ReefLcd::print(const char *text) {
  while (*text) write(*text++);
}
