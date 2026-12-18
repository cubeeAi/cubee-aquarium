#pragma once

#include <cstdint>

#include "esp_lcd_types.h"
#include "reef_water.h"

constexpr int W = 240;
constexpr int H = 240;
constexpr uint16_t BLACK = 0x0000;

// 气泡、鱼食等亮点的面板色阶补偿。
uint16_t reefDaylightColor(uint16_t color);

// 阴影使用屏幕像素坐标，半轴为 0 表示没有可见摆件。
struct ReefContactShadow { int x = 0, y = 0, rx = 0, ry = 0; };

/** 经典 ESP32 使用静态索引画布，保留上游 240×240 像素及 RGB565 色值。 */
class ReefLcd {
 public:
  // 初始化已在纯色测试通过的 SPI 引脚，设置原鱼缸的窗口和方向。
  void init();

  // 按整帧清空像素并重建调色板，完整画面完成后再提交给面板。
  void fillScreen(uint16_t color);
  void push();

  // 索引背景按 2 倍展开，调用方传入最终面板调色板。0 号精灵像素透明。
  void beginIndexed2x(const uint8_t *rgb565, const uint8_t *frame, int colors);
  void drawIndexed2x(const uint8_t *sprite, int x, int y, int width, int height, const uint8_t *tints);
  // 在绘制摆件前压暗底色，背景输入为原始 120×120 索引。
  void drawContactShadow(const ReefContactShadow &shadow, const uint8_t *background,
                         const uint8_t *softShade, const uint8_t *contactShade);
  // 最近邻采样原始鱼形，根据水层查色，后层鱼还要裁去被场景挡住的像素。
  void drawFish(const uint8_t *sprite, int x, int y, int width, int height, bool flip,
                const reef::FishShades &shades, const uint8_t *background,
                const reef::Foreground *foreground);
  void drawCircle(int x, int y, int radius, uint16_t color);
  void drawPixel(int x, int y, uint16_t color);

 private:
  uint8_t colorIndex(uint16_t color);
  esp_lcd_panel_handle_t panel_ = nullptr;
  uint8_t pixels_[W * H] = {};
  uint16_t palette_[256] = {};
  int colors_ = 1;
};
