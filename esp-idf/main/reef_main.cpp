#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "reef_coral.h"
#include "reef_farm.h"
#include "reef_http.h"
#include "reef_lcd.h"
#include "reef_network.h"
#include "reef_scene.h"

namespace {
using namespace reef_coral;
ReefLcd canvas;
std::shared_ptr<const reef::Frame> renderedFrame;
std::shared_ptr<const reef::farm::Visual> renderedFarm;
reef::Palette farmPalette;
std::vector<std::vector<uint8_t>> farmPixels;
static_assert(W == kBackgroundSide * 2 && H == kBackgroundSide * 2);
constexpr int kMinDepth = 24;
constexpr int kCruiseDepth = 194;

uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// 限定场景内的有界随机数，范围左闭右开。
int randomBetween(int low, int high) {
  return low + esp_random() % static_cast<uint32_t>(high - low);
}

struct Swimmer {
  float x, y, speed;
  int direction;
  float vx = 0, vy = 0, ty = 0;
  uint32_t nextTurn = 0, nextBubble = 0;
};

// 位置取鱼图左边和中心高度。数组顺序与珊瑚素材包中的六张鱼图一致。
Swimmer swimmers[kCount] = {
    {17, 54, 18, 1}, {93, 48, 15, -1}, {173, 62, 16, -1},
    {34, 115, 17, 1}, {110, 146, 13, -1}, {185, 165, 15, 1},
};

struct Bounds { float left, right, top, bottom; };

Bounds swimBounds(float x, float y) {
  // 32 像素精灵外加上下 2 像素的摆动空间。
  return {x, x + kSpriteExtent, y - 18, y + 18};
}

bool bodiesOverlap(Bounds a, Bounds b) {
  if (a.right < 0 || a.left >= W || b.right < 0 || b.left >= W) return false;
  constexpr int gap = 5;
  return a.left < b.right + gap && a.right + gap > b.left &&
         a.top < b.bottom + gap && a.bottom + gap > b.top;
}

#include "reef_local_controls.h"

struct Bubble {
  float x = 0, y = -8, speed = 0, phase = 0;
  bool ambient = false;
};
Bubble bubbles[16];
uint32_t lastFrame = 0, lastLog = 0, frames = 0;

bool canMove(size_t i, size_t count, float x, float y) {
  const Bounds body = swimBounds(x, y);
  for (size_t j = 0; j < count; ++j) {
    if (j != i && bodiesOverlap(body, swimBounds(swimmers[j].x, swimmers[j].y)))
      return false;
  }
  return true;
}

/** 按当前布局的鱼数执行本地巡游和避让，画面边缘用于循环进出。 */
void updateSwimmers(size_t count, float dt, uint32_t now) {
  float desiredY[kCount]{};
  for (size_t i = 0; i < count; ++i) {
    auto &fish = swimmers[i];
    if (!fish.nextTurn || static_cast<int32_t>(now - fish.nextTurn) >= 0) {
      if (fish.nextTurn && fish.x > 8 && fish.x + kSpriteExtent < W - 8 && randomBetween(0, 3) == 0)
        fish.direction = -fish.direction;
      fish.vx = fish.speed * (0.85f + randomBetween(0, 31) / 100.f);
      fish.ty = randomBetween(kMinDepth, kCruiseDepth + 1);
      fish.nextTurn = now + randomBetween(4500, 10000);
    }
    desiredY[i] = fmaxf(-8, fminf(8, (fish.ty - fish.y) * .35f));
  }
  for (size_t i = 0; i < count; ++i) for (size_t j = i + 1; j < count; ++j) {
    const auto &a = swimmers[i], &b = swimmers[j];
    const float distance = b.y - a.y;
    if (fabsf(a.x - b.x) < kSpriteExtent + 42 && fabsf(distance) < 45) {
      const float push = (45 - fabsf(distance)) * (distance >= 0 ? .5f : -.5f);
      desiredY[i] -= push;
      desiredY[j] += push;
    }
  }
  for (size_t i = 0; i < count; ++i) {
    auto &fish = swimmers[i];
    fish.vy += (fmaxf(-14, fminf(14, desiredY[i])) - fish.vy) * (1 - expf(-dt * 2));
    const float targetY = fmaxf(kMinDepth, fminf(fmaxf(kCruiseDepth, fish.y), fish.y + fish.vy * dt));
    if (canMove(i, count, fish.x, targetY)) fish.y = targetY;
    else fish.vy = 0;

    float targetX = fish.x + fish.direction * fish.vx * dt;
    if (fish.direction > 0 && targetX > W + 6) targetX = -kSpriteExtent - 6;
    if (fish.direction < 0 && targetX < -kSpriteExtent - 6) targetX = W + 6;
    if (canMove(i, count, targetX, fish.y)) fish.x = targetX;
  }
}

/** 初始化屏幕和存档，给本地巡游鱼错开初次冒泡时间。 */
void setupScene() {
  canvas.init();
  lastFrame = nowMs();
  for (int i = 0; i < 3; ++i) {
    bubbles[i] = {float(randomBetween(10, W - 10)), float(randomBetween(18, H - 15)),
                  float(randomBetween(9, 18)), float(i), true};
  }
  for (int i = 0; i < kCount; ++i) swimmers[i].nextBubble = lastFrame + 1000 + 700 * i;
  setupLocalControls();
  reef::prepare();
  reef::farm::prepare();
}

void drawBubbles(float dt, float seconds) {
  for (auto &bubble : bubbles) {
    if (bubble.y < -4) {
      if (!bubble.ambient) continue;
      bubble.x = randomBetween(10, W - 10);
      bubble.y = H - 16;
    }
    bubble.y -= bubble.speed * dt;
    const int radius = bubble.ambient ? 2 : 1;
    canvas.drawCircle(int(bubble.x + sinf(seconds * 1.4f + bubble.phase) * 2), int(bubble.y),
                      radius, bubble.ambient ? 0x536c : 0x9dd3);
  }
}

/** 精灵已在场景任务中量化到同一色表，绘制线程只按整数倍放大和镜像。 */
void drawFish(const reef::Frame &frame, uint32_t now, float seconds) {
  for (size_t i = 0; i < frame.fish.size(); ++i) {
    auto &fish = swimmers[i];
    const float y = fish.y + sinf(seconds * .88f + i * 1.1f) * 2;
    const auto &image = frame.fish[i];
    canvas.drawIndexed2x(image.pixels.data(), int(fish.x), int(y) - kSpriteExtent / 2,
                         image.width, image.height, fish.direction < 0);
    if (static_cast<int32_t>(now - fish.nextBubble) < 0) continue;
    fish.nextBubble = now + randomBetween(3500, 6000);
    const float mouth = fish.x + (fish.direction > 0 ? kSpriteExtent - 3 : 3);
    if (mouth < 4 || mouth >= W - 4) continue;
    for (auto &bubble : bubbles) if (!bubble.ambient && bubble.y < -4) {
      bubble = {mouth, y, float(randomBetween(15, 23)), float(i), false};
      break;
    }
  }
}

// 只有布局、批次或成长基线变更时才重映射颜色。活动鱼的原始精灵不属于造景。
void updateFarmPalette(const reef::Frame &frame) {
  farmPalette = frame.palette;
  farmPixels.clear();
  if (!renderedFarm) return;
  for (const auto &entry : renderedFarm->batches) {
    auto &pixels = farmPixels.emplace_back();
    if (!entry.sprite) continue;
    const auto &source = *entry.sprite;
    uint8_t map[256]{};
    for (int i = 1; i < source.palette.colors; ++i) {
      const uint16_t color = source.palette.bytes[i * 2] | (source.palette.bytes[i * 2 + 1] << 8);
      map[i] = farmPalette.map(color);
    }
    pixels.reserve(source.image.pixels.size());
    for (uint8_t index : source.image.pixels) pixels.push_back(map[index]);
  }
}

// 位置由批次和个体序号决定。同一种鱼在不同时间投放拥有各自的动画和成长宽度。
void drawFarmFish(uint64_t now) {
  const uint64_t elapsed = now > renderedFarm->atMs ? now - renderedFarm->atMs : 0;
  for (size_t i = 0; i < renderedFarm->batches.size(); ++i) {
    const auto &entry = renderedFarm->batches[i];
    if (farmPixels[i].empty()) continue;
    const auto &image = entry.sprite->image;
    const int width = entry.batch.widthAt(elapsed);
    const int height = std::max(1, width * image.height / image.width);
    for (int j = 0; j < entry.batch.count; ++j) {
      const uint32_t seed = uint32_t(entry.batch.id ^ (entry.batch.id >> 32)) * 2654435761U +
                            uint32_t(j) * 2246822519U;
      const unsigned speed = 10 + seed % 11;
      const int adultWidth = entry.batch.rules.adultWidth;
      const int span = W + adultWidth + 12;
      const unsigned swim = ((now / 20 * speed / 50) + ((seed >> 8) % span)) % span;
      const bool flip = seed & 1;
      const int x = flip ? W + 6 - int(swim) : int(swim) - adultWidth - 6;
      const float phase = float(now % 14000) / 14000 * 6.2831853f + float(seed % 63) / 10;
      const int y = 30 + int((seed >> 16) % 158) + int(sinf(phase) * 8) - height / 2;
      canvas.drawScaled(farmPixels[i].data(), image.width, image.height, x, y, width, height, flip);
    }
  }
}

void renderFrame(uint32_t now) {
  const float dt = fminf((now - lastFrame) / 1000.f, .25f);
  const float seconds = now / 1000.f;
  lastFrame = now;
  const auto frame = reef::frame();
  if (!frame) {
    canvas.fillScreen(BLACK);
    return;
  }
  const auto farm = reef::farm::visual();
  if (frame != renderedFrame || farm != renderedFarm) {
    // 两个快照各自提交；安装失败时旧造景和已养成的鱼仍在原画面。
    renderedFrame = frame;
    renderedFarm = farm;
    updateFarmPalette(*frame);
  }
  const auto *background = frame->background.pixels.empty()
      ? coralStart + kBackgroundOffset : frame->background.pixels.data();
  const auto &palette = renderedFarm ? farmPalette : frame->palette;
  canvas.beginIndexed2x(palette.bytes, background, palette.colors);
  for (const auto &prop : frame->objects)
    canvas.drawIndexed2x(prop.image.pixels.data(), prop.x, prop.y,
                         prop.image.width, prop.image.height, false);
  drawBubbles(dt, seconds);
  if (renderedFarm) {
    drawFarmFish(esp_timer_get_time() / 1000);
  } else {
    updateSwimmers(frame->fish.size(), dt, now);
    drawFish(*frame, now, seconds);
  }
}
}  // namespace

extern "C" void app_main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("REEF_CORAL ESP-IDF boot\n");
  setupScene();
  for (;;) {
    tickLocalControls(nowMs());
    const uint64_t monotonic = esp_timer_get_time() / 1000;
    const uint32_t now = static_cast<uint32_t>(monotonic);
    if (now - lastFrame < 75) {
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    // 成长独立于 Wi-Fi 任务，绘制读取场景与鱼群各自发布的快照。
    reef::farm::tick(monotonic);
    renderFrame(now);
    canvas.push();
    ++frames;
    if (now - lastLog > 5000) {
      lastLog = now;
      std::printf("REEF_CORAL alive frames=%lu uptime=%lu freeheap=%lu\n",
                  (unsigned long)frames, (unsigned long)now, (unsigned long)esp_get_free_heap_size());
    }
  }
}
