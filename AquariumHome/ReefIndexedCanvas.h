#pragma once

#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <cstring>

/*
 * ReefIndexedCanvas 供经典 ESP32 使用。Pocket Reef 的场景使用少量 RGB565
 * 颜色，因此每个像素只保存调色板下标，刷屏时逐行还原原始色值。
 * 像素缓冲随全局实例静态分配，避免启动时申请一块 115200 字节的连续堆内存。
 */
template <int16_t Width, int16_t Height>
class ReefIndexedCanvas : public Adafruit_GFX {
 public:
  ReefIndexedCanvas() : Adafruit_GFX(Width, Height) {}

  // 坐标采用上游 240×240 逻辑，屏幕边缘的半身鱼可以由画布直接裁切。
  void drawPixel(int16_t x, int16_t y, uint16_t color) override {
    if (x < 0 || x >= Width || y < 0 || y >= Height) return;
    pixels_[y * Width + x] = paletteIndex(color);
  }

  // 上游每帧都清屏。重置调色板可避免跨帧累积未使用的颜色。
  void fillScreen(uint16_t color) override {
    palette_[0] = color;
    paletteSize_ = 1;
    std::memset(pixels_, 0, sizeof(pixels_));
  }

  // 在一次 SPI 事务内发送整屏。writePixels 默认同步读取行缓冲，
  // 下一行覆盖该缓冲时，上一行的数据已经发送完毕。
  void pushTo(Adafruit_ST7789 &display) const {
    uint16_t row[Width];
    display.startWrite();
    display.setAddrWindow(0, 0, Width, Height);
    for (int y = 0; y < Height; ++y) {
      const uint8_t *src = pixels_ + y * Width;
      for (int x = 0; x < Width; ++x) row[x] = palette_[src[x]];
      display.writePixels(row, Width);
    }
    display.endWrite();
  }

 private:
  static constexpr uint16_t kPaletteCapacity = 256;
  uint8_t pixels_[Width * Height] = {};
  uint16_t palette_[kPaletteCapacity] = {};
  uint16_t paletteSize_ = 1;

  // 仅在首次遇到新色值时写入调色板，已存在的 RGB565 色值直接复用。
  // 若单帧超过索引容量，多余色值按该帧背景色绘制，避免越界。
  uint8_t paletteIndex(uint16_t color) {
    for (uint16_t i = 0; i < paletteSize_; ++i) {
      if (palette_[i] == color) return static_cast<uint8_t>(i);
    }
    if (paletteSize_ == kPaletteCapacity) return 0;
    palette_[paletteSize_] = color;
    return static_cast<uint8_t>(paletteSize_++);
  }
};
