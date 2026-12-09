#pragma once

#include <cstdint>

#include "esp_lcd_types.h"

constexpr int W = 240;
constexpr int H = 240;
constexpr uint16_t BLACK = 0x0000;

/** 经典 ESP32 使用静态索引画布，保留上游 240×240 像素及 RGB565 色值。 */
class ReefLcd {
 public:
  // 初始化已在纯色测试通过的 SPI 引脚，设置原鱼缸的窗口和方向。
  void init();

  // 按整帧清空像素并重建调色板，完整画面完成后再提交给面板。
  void fillScreen(uint16_t color);
  void push();

  // 索引背景按 2 倍展开，只在帧开始时载入调色板，0 号精灵像素透明。
  void beginIndexed2x(const uint8_t *rgb565, const uint8_t *frame, int colors);
  void drawIndexed2x(const uint8_t *sprite, int x, int y, int width, int height, bool flip);
  // 任意整数宽高缩放。调用方先把鱼精灵重映射到当前帧色表。
  void drawScaled(const uint8_t *sprite, int sw, int sh, int x, int y,
                  int width, int height, bool flip);
  void drawCircle(int x, int y, int radius, uint16_t color);

 private:
  void drawPixel(int x, int y, uint16_t color);
  uint8_t colorIndex(uint16_t color);
  esp_lcd_panel_handle_t panel_ = nullptr;
  uint8_t pixels_[W * H] = {};
  uint16_t palette_[256] = {};
  int colors_ = 1;
};
