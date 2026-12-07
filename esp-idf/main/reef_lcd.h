#pragma once

#include <cstdint>

#include "esp_lcd_types.h"

constexpr int W = 240;
constexpr int H = 240;
constexpr uint16_t BLACK = 0x0000;
constexpr uint16_t WHITE = 0xffff;

/** 经典 ESP32 使用静态索引画布，保留上游 240×240 像素及 RGB565 色值。 */
class ReefLcd {
 public:
  // 初始化已在纯色测试通过的 SPI 引脚，设置原鱼缸的窗口和方向。
  void init();

  // 按整帧清空像素并重建调色板，完整画面完成后再提交给面板。
  void fillScreen(uint16_t color);
  void push();
  void drawPixel(int x, int y, uint16_t color);
  void drawLine(int x0, int y0, int x1, int y1, uint16_t color);
  void drawCircle(int x, int y, int radius, uint16_t color);

  // 文本按照上游 5×7 字形逐点绘制，超出画面的像素直接裁切。
  void setTextSize(int scale) { scale_ = scale; }
  void setTextColor(uint16_t color) { ink_ = color; }
  void setCursor(int x, int y) { x_ = x; y_ = y; }
  void write(char c);
  void print(const char *text);

 private:
  uint8_t colorIndex(uint16_t color);
  esp_lcd_panel_handle_t panel_ = nullptr;
  uint8_t pixels_[W * H] = {};
  uint16_t palette_[256] = {};
  int colors_ = 1;
  int x_ = 0, y_ = 0, scale_ = 1;
  uint16_t ink_ = WHITE;
};
