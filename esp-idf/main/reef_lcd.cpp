#include "reef_lcd.h"
#include "reef_assets.h"

#include <algorithm>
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

// BLK 接 3.3 V，棱镜在白天的可见度通过抬升 LCD 中间色阶改善，黑底和高光端点保持固定。
constexpr int liftChannel(int value, int limit) {
  return value + (value * (limit - value) + limit) / (2 * limit);
}

constexpr uint16_t daylightColor(uint16_t rgb) {
  return uint16_t((liftChannel(rgb >> 11, 31) << 11) |
                  (liftChannel((rgb >> 5) & 63, 63) << 5) |
                  liftChannel(rgb & 31, 31));
}

static_assert(daylightColor(0) == 0 && daylightColor(0xffff) == 0xffff);
static_assert(daylightColor(0x8410) > 0x8410);

/** DMA 中断只通知绘制任务，像素缓冲在信号到达前保持不变。 */
bool colorDone(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t *, void *arg) {
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(arg), &woken);
  return woken == pdTRUE;
}

} // namespace

uint16_t reefDaylightColor(uint16_t color) { return daylightColor(color); }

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
  palette_[0] = reefDaylightColor(color);
  colors_ = 1;
  std::memset(pixels_, 0, sizeof pixels_);
}

void ReefLcd::beginIndexed2x(const uint8_t *rgb565, const uint8_t *frame, int colors) {
  colors_ = colors;
  for (int i = 0; i < colors; ++i) {
    palette_[i] = rgb565[i * 2] | (rgb565[i * 2 + 1] << 8);
  }
  for (int y = 0; y < H; y += 2) {
    auto *line = pixels_ + y * W;
    for (int x = 0; x < W; x += 2) line[x] = line[x + 1] = *frame++;
    std::memcpy(line + W, line, W);
  }
}

void ReefLcd::drawIndexed2x(const uint8_t *sprite, int x, int y, int width, int height, const uint8_t *tints) {
  for (int sy = 0; sy < height; ++sy) {
    for (int sx = 0; sx < width; ++sx) {
      const uint8_t source = sprite[sy * width + sx];
      if (!source) continue;
      const uint8_t index = tints[source];
      const int left = x + sx * 2, top = y + sy * 2;
      for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
        const int px = left + dx, py = top + dy;
        if (px >= 0 && px < W && py >= 0 && py < H) pixels_[py * W + px] = index;
      }
    }
  }
}

void ReefLcd::drawContactShadow(const ReefContactShadow &shadow, const uint8_t *background,
                                const uint8_t *softShade, const uint8_t *contactShade) {
  if (!shadow.rx || !shadow.ry) return;
  const int rx2 = shadow.rx * shadow.rx, ry2 = shadow.ry * shadow.ry;
  const int radius = rx2 * ry2;
  for (int py = std::max(0, shadow.y - shadow.ry); py <= std::min(H - 1, shadow.y + shadow.ry); ++py) {
    const int dy = py - shadow.y;
    for (int px = std::max(0, shadow.x - shadow.rx); px <= std::min(W - 1, shadow.x + shadow.rx); ++px) {
      const int dx = px - shadow.x;
      const int distance = dx * dx * ry2 + dy * dy * rx2;
      // 接触面最深，边缘只略微压暗。以原背景为底色，重叠时不会叠成黑块。
      if (distance <= radius) {
        const auto *shade = distance <= radius / 3 ? contactShade : softShade;
        pixels_[py * W + px] = shade[background[(py / 2) * (W / 2) + px / 2]];
      }
    }
  }
}

void ReefLcd::drawFish(const uint8_t *sprite, int x, int y, int width, int height, bool flip,
                       const reef::FishShades &shades, const uint8_t *background,
                       const reef::Foreground *foreground) {
  constexpr int side = reef::kSpriteSide;
  if (!sprite || width <= 0 || height <= 0) return;
  const int left = std::max(0, x), right = std::min(W, x + width);
  const int top = std::max(0, y), bottom = std::min(H, y + height);
  uint8_t columns[W];
  for (int px = left; px < right; ++px) {
    const int sx = (px - x) * side / width;
    columns[px] = flip ? side - 1 - sx : sx;
  }
  for (int py = top; py < bottom; ++py) {
    const int dy = py - y;
    const auto *line = sprite + dy * side / height * side;
    const auto &ink = shades[std::clamp((py + dy - 20) / 64, 0, 2)];
    auto *row = pixels_ + py * W;
    for (int px = left; px < right; ++px) {
      const uint8_t pixel = line[columns[px]];
      if (!pixel) continue;
      if (foreground && foreground->contains(px, py, background[py / 2 * reef::kBackgroundSide + px / 2])) continue;
      row[px] = ink[pixel];
    }
  }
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
  if (x >= 0 && x < W && y >= 0 && y < H) pixels_[y * W + x] = colorIndex(reefDaylightColor(color));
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
