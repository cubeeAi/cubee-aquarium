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

#include "reef_farm.h"
#include "reef_feeding.h"
#include "reef_http.h"
#include "reef_lcd.h"
#include "reef_network.h"
#include "reef_scene.h"

namespace {
ReefLcd canvas;
reef::FeedingAnimation feedingAnimation;
std::shared_ptr<const reef::Frame> renderedFrame;
std::shared_ptr<const reef::farm::Visual> renderedFarm;
reef::Palette renderPalette;
std::array<ReefContactShadow, reef::kObjects> objectShadows{};
std::array<uint8_t, 256> objectTints{}, softShades{}, contactShades{};
// 前后游层共用精灵与摆尾帧，只需各保存三张 256 项着色表。
std::array<reef::FishShades, 2> fishShades{};
reef::Foreground foreground;
static_assert(W == reef::kBackgroundSide * 2 && H == reef::kBackgroundSide * 2);
// 手机端在 240 单位宽的画布上按 32 × (0.55 + 0.45 × 成长比例) 绘制。
constexpr int kAdultDisplayWidth = 32;
int displayWidth(int growthPermille) {
  return (kAdultDisplayWidth * (550000 + 450 * growthPermille) + 500000) / 1000000;
}

uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// 限定场景内的有界随机数，范围左闭右开。
int randomBetween(int low, int high) {
  return low + esp_random() % static_cast<uint32_t>(high - low);
}

// 游动轨迹使用屏幕中心点，背景切换和成长检查点复用鱼位。
std::array<reef::FishMotion, reef::kFish> sceneFish{};
uint32_t nextFishBubble = 0;
size_t bubbleFishCursor = 0;
struct FarmFish {
  uint64_t batch = 0;
  unsigned index = 0;
  size_t entry = 0;
  reef::FishMotion motion;
};
std::array<FarmFish, reef::kFish> farmFish{};

// 缓存按面板色表映射后的中间帧和各个摆尾姿态。
struct CachedFish {
  reef::FishProfile profile;
  const uint8_t *neutral = nullptr;
  reef::FishPixels remapped;
  reef::FishFrames frames;
};
std::array<CachedFish, reef::kFish> fishCache{};
std::array<size_t, reef::kFish> fishArtSlots{};
float swimClock = 0;

#include "reef_local_controls.h"

struct Bubble {
  float x = 0, y = -8, speed = 0, phase = 0;
  bool ambient = false;
};
Bubble bubbles[16];
uint32_t fishBubblesEmitted = 0;
uint32_t lastFrame = 0, lastLog = 0, frames = 0;

/** 初始化屏幕和存档，并把开局展示鱼分散在不同起点及水层。 */
void setupScene() {
  canvas.init();
  lastFrame = nowMs();
  nextFishBubble = lastFrame + 2300;
  for (int i = 0; i < 2; ++i) {
    bubbles[i] = {float(randomBetween(10, W - 10)), float(randomBetween(18, H - 15)),
                  float(randomBetween(9, 18)), float(i), true};
  }
  constexpr float starts[][3] = {
      {45, 54, 18}, {121, 48, 15}, {195, 62, 16},
      {53, 135, 17}, {132, 153, 13}, {208, 166, 15},
  };
  for (size_t i = 0; i < sceneFish.size(); ++i) {
    const auto facing = i % 3 == 0 || i == 5 ? reef::Facing::Right : reef::Facing::Left;
    sceneFish[i].start(starts[i][0], starts[i][1], starts[i][2], i * .97f, facing);
  }
  setupLocalControls();
  reef::prepare();
  reef::farm::prepare();
  reef::migrateStarterResources();
}

// 灰蓝边缘配一个小高光，泡泡经过亮水、深水和珊瑚时都保留可辨认的形状。
void drawBubbles(float dt, float seconds) {
  for (auto &bubble : bubbles) {
    if (bubble.y < -4) {
      if (!bubble.ambient) continue;
      bubble.x = randomBetween(10, W - 10);
      bubble.y = H - 16;
    }
    bubble.y -= bubble.speed * dt;
    const int x = int(bubble.x + sinf(seconds * 1.4f + bubble.phase) * 2), y = int(bubble.y);
    const int radius = bubble.ambient ? 1 : 2;
    canvas.drawCircle(x, y, radius, 0x2c56);
    canvas.drawPixel(x, y - radius, 0xc75f);
  }
}

// 展示鱼和养成鱼轮流吐泡。一次只冒一个小泡，追食和咬食时把机会留给下一条。
void emitFishBubble(size_t index, size_t count, const reef::FishMotion &motion,
                    const reef::FishProfile &profile, int width, uint32_t now, bool eating) {
  if (index != bubbleFishCursor % count || static_cast<int32_t>(now - nextFishBubble) < 0) return;
  bubbleFishCursor = (index + 1) % count;
  nextFishBubble = now + (eating ? 650 : randomBetween(2300, 4600));
  if (eating) return;

  const int direction = profile.native == reef::Facing::Unknown ? 0 : static_cast<int>(motion.facing);
  const float mouth = motion.x + direction * motion.drawWidth(profile, width) * .42f;
  for (auto &bubble : bubbles) if (!bubble.ambient && bubble.y < -4) {
    bubble = {mouth, motion.y + width * .05f, float(randomBetween(17, 25)), float(index), false};
    ++fishBubblesEmitted;
    break;
  }
}

// 养成快照的时间、喂养和成长规则可以变化，仍共用同一精灵及色表。
bool sameFarmArt(const reef::farm::Visual *before, const reef::farm::Visual *after) {
  if (before == after) return true;
  if (!before || !after || before->batches.size() != after->batches.size()) return false;
  for (size_t i = 0; i < before->batches.size(); ++i) {
    const auto &a = before->batches[i], &b = after->batches[i];
    if (a.sprite != b.sprite || a.batch.resource.key != b.batch.resource.key ||
        a.batch.count != b.batch.count) return false;
  }
  return true;
}

// 从 RIP1 的小端 RGB565 调色板读取单色。
uint16_t paletteColor(const reef::Palette &palette, uint8_t index) {
  return palette.bytes[index * 2] | (palette.bytes[index * 2 + 1] << 8);
}

// 仅在切换布局或所用素材时重建面板调色板和精灵索引。
void prepareFishArt(const reef::Frame &frame, const reef::farm::Visual *farm) {
  struct Source {
    const uint8_t *neutral = nullptr;
    reef::FishProfile profile;
    reef::FishPixels mapped;
  };
  std::array<Source, reef::kFish> sources{};
  const size_t count = farm ? farm->batches.size() : frame.fish.size();
  // 背景使用原有编号。只给它实际依赖的调色板范围保留位置，鱼色先于摆件和阴影入表。
  renderPalette = frame.palette;
  const auto *background = frame.background.data();
  renderPalette.colors = 1 + *std::max_element(background, background + reef::kBackgroundSide * reef::kBackgroundSide);
  for (int i = 0; i < renderPalette.colors; ++i) {
    const uint16_t color = reef::sceneryColor(paletteColor(frame.palette, i));
    renderPalette.bytes[i * 2] = color & 0xff;
    renderPalette.bytes[i * 2 + 1] = color >> 8;
  }
  // 与样片共用深蓝和浅青参考色。满表时摆件、阴影仍能选到相同的近似色阶。
  renderPalette.map(0x10c7);
  renderPalette.map(0x8e5c);
  const auto load = [&](size_t i, const reef::Image &image, const reef::Palette &palette,
                        std::string_view key) {
    auto &source = sources[i];
    source.profile = reef::fishProfile(key);
    source.neutral = source.mapped.data();

    // 所有物种都使用安装包的原始轮廓、颜色和透明位。
    uint8_t map[256]{};
    for (size_t j = 0; j < source.mapped.size(); ++j) {
      const uint8_t pixel = image.data()[j];
      if (!pixel) continue;
      auto &index = map[pixel];
      if (!index) index = renderPalette.map(paletteColor(palette, pixel));
      source.mapped[j] = index;
    }
  };
  if (farm) {
    for (size_t i = 0; i < count; ++i) {
      const auto &entry = farm->batches[i];
      if (entry.sprite) load(i, entry.sprite->image, entry.sprite->palette, entry.batch.resource.key);
    }
  } else {
    for (size_t i = 0; i < count; ++i) load(i, frame.fish[i].image, frame.palette, frame.fish[i].key);
  }

  const auto matching = [](const Source &source) {
    return std::find_if(fishCache.begin(), fishCache.end(), [&](const CachedFish &art) {
      return art.neutral && art.profile == source.profile &&
             std::equal(art.neutral, art.neutral + reef::FishPixels{}.size(), source.neutral);
    });
  };
  std::array<bool, reef::kFish> used{};
  fishArtSlots.fill(fishCache.size());
  // 先保留仍在显示的帧，再重用空槽。重复素材及色号未变的鱼继续共享尾帧。
  for (size_t i = 0; i < count; ++i) {
    if (!sources[i].neutral) continue;
    const auto found = matching(sources[i]);
    if (found == fishCache.end()) continue;
    fishArtSlots[i] = found - fishCache.begin();
    used[fishArtSlots[i]] = true;
  }
  for (size_t i = 0; i < count; ++i) {
    const auto &source = sources[i];
    if (!source.neutral) continue;
    size_t slot = fishArtSlots[i];
    if (slot == fishCache.size()) {
      const auto found = matching(source);
      if (found == fishCache.end()) {
        slot = std::find(used.begin(), used.end(), false) - used.begin();
        fishCache[slot].profile = source.profile;
        fishCache[slot].frames.prepare(source.neutral, source.profile);
      } else {
        slot = found - fishCache.begin();
      }
      fishArtSlots[i] = slot;
      used[slot] = true;
    }
    auto &art = fishCache[slot];
    art.remapped = source.mapped;
    art.neutral = art.remapped.data();
  }
  for (size_t i = 0; i < used.size(); ++i) {
    if (!used[i]) {
      fishCache[i].neutral = nullptr;
      fishCache[i].frames = {};
    }
  }
}

uint16_t blendColor(uint16_t base, uint16_t tint, int parts) {
  const auto mix = [&](int shift, int mask) {
    const int a = (base >> shift) & mask, b = (tint >> shift) & mask;
    return ((a * (8 - parts) + b * parts + 4) / 8) << shift;
  };
  return mix(11, 31) | mix(5, 63) | mix(0, 31);
}

// 中景泳道经过左右摆件与背景近岸。珊瑚礁中第四条沿前景游动。
bool farLane(size_t lane, const reef::Frame &frame) {
  return lane == 2 || lane == 4 || (lane == 3 && frame.backgroundKey != "coral-reef");
}

// 仅在鱼群素材或布局变化时，按可见个体预映射所需颜色，给摆件留下其余色号。
void prepareWater(const reef::Frame &frame, const reef::farm::Visual *farm) {
  foreground = reef::sceneForeground(frame.backgroundKey, frame.palette);
  const auto light = reef::sampleWater(frame.background.data(), renderPalette);
  fishShades = {};
  const size_t entries = farm ? farm->batches.size() : frame.fish.size();
  size_t lane = 0;
  for (size_t entry = 0; entry < entries; ++entry) {
    const size_t slot = fishArtSlots[entry];
    if (slot >= fishCache.size()) continue;
    const int count = farm ? farm->batches[entry].batch.count : 1;
    for (int n = 0; n < count; ++n, ++lane) {
      const bool far = farLane(lane, frame);
      auto &shades = fishShades[far];
      for (const uint8_t pixel : fishCache[slot].remapped) {
        if (!pixel || shades[0][pixel]) continue;
        const auto original = paletteColor(renderPalette, pixel);
        for (int band = 0; band < 3; ++band)
          shades[band][pixel] = renderPalette.map(light.fishColor(original, far, band));
      }
    }
  }
}

// 以实际可见像素确定接触面。素材的透明边不改变阴影位置。
ReefContactShadow prepareDecoration(const reef::PlacedImage &prop, const reef::Palette &original,
                                    uint16_t water) {
  const auto &image = prop.image;
  int left = image.width, right = -1, bottom = -1;
  for (int y = 0; y < image.height; ++y) for (int x = 0; x < image.width; ++x) {
    const uint8_t index = image.data()[y * image.width + x];
    if (!index) continue;
    bottom = y;
    if (!objectTints[index])
      objectTints[index] = renderPalette.map(reef::sceneryColor(blendColor(paletteColor(original, index), water, 1)));
  }
  if (bottom < 0) return {};
  for (int y = std::max(0, bottom - 1); y <= bottom; ++y) for (int x = 0; x < image.width; ++x) {
    if (!image.data()[y * image.width + x]) continue;
    left = std::min(left, x);
    right = std::max(right, x);
  }
  const int rx = std::max(3, (right - left + 1) * 5 / 4);
  return {prop.x + left + right + 1, std::min(H - 1, prop.y + 2 * bottom + 1),
          rx, std::clamp(rx / 5, 2, 5)};
}

// 只为摆件附近使用的底色生成阴影索引，色表空间优先留给精灵原色。
void prepareDecorations(const reef::Frame &frame) {
  constexpr int side = reef::kBackgroundSide;
  constexpr uint16_t shade = 0x08c6;
  const auto *background = frame.background.data();
  const uint16_t water = paletteColor(frame.palette, background[(side / 3) * side + side / 2]);
  objectTints.fill(0);
  softShades.fill(0xff);  // 可分配的素材索引最多到 251。
  for (size_t i = 0; i < frame.objects.size(); ++i) {
    auto &shadow = objectShadows[i];
    shadow = prepareDecoration(frame.objects[i], frame.palette, water);
    if (!shadow.rx) continue;
    for (int y = std::max(0, shadow.y - shadow.ry) / 2; y <= std::min(H - 1, shadow.y + shadow.ry) / 2; ++y) {
      for (int x = std::max(0, shadow.x - shadow.rx) / 2; x <= std::min(W - 1, shadow.x + shadow.rx) / 2; ++x) {
        const uint8_t index = background[y * side + x];
        if (softShades[index] != 0xff) continue;
        const uint16_t ground = paletteColor(frame.palette, index);
        softShades[index] = renderPalette.map(reef::sceneryColor(blendColor(ground, shade, 1)));
        contactShades[index] = renderPalette.map(reef::sceneryColor(blendColor(ground, shade, 3)));
      }
    }
  }
}

// 批次内的个体序号稳定。只给新投放、重新绑定或刚恢复可见素材的鱼分配出生位置。
void syncFarmFish(const reef::farm::Visual *farm) {
  // 前三条优先错开在开阔水层。成鱼和幼鱼继续沿用各自的生长尺寸。
  constexpr float depths[] = {54, 79, 120, 177, 105, 169};
  static_assert(std::size(depths) == reef::kFish);
  std::array<FarmFish, reef::kFish> next{};
  if (farm) {
    size_t count = 0;
    const bool sameEpoch = renderedFarm && renderedFarm->epoch == farm->epoch;
    for (size_t entry = 0; entry < farm->batches.size(); ++entry) {
      const auto &visible = farm->batches[entry];
      if (!visible.sprite) continue;
      for (unsigned i = 0; i < unsigned(visible.batch.count); ++i) {
        const float depth = depths[count];
        auto &fish = next[count++];
        fish.batch = visible.batch.id;
        fish.index = i;
        fish.entry = entry;
        const auto prior = std::find_if(farmFish.begin(), farmFish.end(), [&](const FarmFish &other) {
          return other.batch == fish.batch && other.index == i;
        });
        if (sameEpoch && prior != farmFish.end()) {
          fish.motion = prior->motion;
          // 层位变化走原有速度插值，捞鱼及快照刷新时不会跳位。
          fish.motion.homeY = depth;
          continue;
        }
        const uint32_t seed = uint32_t(fish.batch ^ (fish.batch >> 32)) * 2654435761U +
                              i * 2246822519U;
        fish.motion.start(36 + (seed >> 8) % 169, depth, 12 + seed % 10,
                          (seed % 60) * .1f, seed & 1 ? reef::Facing::Left : reef::Facing::Right);
      }
    }
  }
  farmFish = next;
}

// 每个个体每帧只推进一次运动和交互；绘制记录借用本帧有效的精灵与运动状态。
struct Swimmer {
  const CachedFish *art;
  const reef::FishMotion *motion;
  int width;
};
using School = std::array<Swimmer, reef::kFish>;

void drawSchool(const reef::Frame &frame, const School &school, size_t count) {
  for (int layer = 1; layer >= 0; --layer) {
    for (size_t i = 0; i < count; ++i) {
      if (farLane(i, frame) != bool(layer)) continue;
      const auto &fish = school[i];
      const auto &motion = *fish.motion;
      const auto &art = *fish.art;
      const int width = motion.drawWidth(art.profile, fish.width);
      canvas.drawFish(art.frames.pixels(art.neutral, motion.tailPhase()),
                      int(motion.x) - width / 2, int(motion.y) - fish.width / 2, width, fish.width,
                      reef::mirrorFish(art.profile, motion.facing), fishShades[layer],
                      frame.background.data(), layer ? &foreground : nullptr);
    }
    // 按真实布局在两层鱼之间画一次摆件，透明缝隙继续透出后层鱼。
    if (layer == 1) for (const auto &prop : frame.objects)
      canvas.drawIndexed2x(prop.image.data(), prop.x, prop.y, prop.image.width, prop.image.height,
                           objectTints.data());
  }
}

// 展示鱼接近时沿水层轻微避让。实体屏内掉头，避免离屏后从另一侧突然出现。
void drawFish(const reef::Frame &frame, uint32_t now, float dt) {
  const size_t count = frame.fish.size();
  School school{};
  float depthBias[reef::kFish]{};
  for (size_t i = 0; i < count; ++i) for (size_t j = i + 1; j < count; ++j) {
    const auto &a = sceneFish[i], &b = sceneFish[j];
    const float distance = b.y - a.y;
    if (fabsf(a.x - b.x) < kAdultDisplayWidth + 28 && fabsf(distance) < kAdultDisplayWidth) {
      const float push = (kAdultDisplayWidth - fabsf(distance)) * (distance >= 0 ? .45f : -.45f);
      depthBias[i] -= push;
      depthBias[j] += push;
    }
  }
  for (size_t i = 0; i < count; ++i) {
    auto &motion = sceneFish[i];
    const auto &art = fishCache[fishArtSlots[i]];
    motion.advance(art.profile, kAdultDisplayWidth, swimClock, dt, nullptr, depthBias[i]);
    school[i] = {&art, &motion, kAdultDisplayWidth};
    emitFishBubble(i, count, motion, art.profile, kAdultDisplayWidth, now, false);
  }
  drawSchool(frame, school, count);
}

// 喂食只消费已提交的视觉事件，成熟和捞鱼仍由鱼场状态决定。
void drawFarmFish(const reef::Frame &frame, uint64_t now, float dt) {
  School school{};
  const auto &feeding = renderedFarm->feeding;
  const uint64_t elapsed = now > renderedFarm->atMs ? now - renderedFarm->atMs : 0;
  std::array<reef::FeedingFish, reef::kFish> candidates{};
  size_t count = 0;
  for (; count < farmFish.size() && farmFish[count].batch; ++count) {
    const auto &fish = farmFish[count];
    if (std::find(feeding.batches.begin(), feeding.batches.end(), fish.batch) != feeding.batches.end())
      candidates[count] = {fish.batch, fish.index, fish.motion.x, fish.motion.y};
  }
  feedingAnimation.update(renderedFarm->epoch, feeding.id, feeding.atMs, now, candidates);

  for (size_t i = 0; i < count; ++i) {
    auto &fish = farmFish[i];
    const auto &batch = renderedFarm->batches[fish.entry].batch;
    const auto &art = fishCache[fishArtSlots[fish.entry]];
    const int width = displayWidth(batch.growthAt(elapsed));
    auto *food = feedingAnimation.target(fish.batch, fish.index, fish.motion);
    fish.motion.advance(art.profile, width, swimClock, dt, food);
    school[i] = {&art, &fish.motion, width};
    emitFishBubble(i, count, fish.motion, art.profile, width, static_cast<uint32_t>(now),
                   (food && food->visible) || fish.motion.bite > 0);
  }
  drawSchool(frame, school, count);
  // 颗粒与气泡使用不同颜色，棱镜屏上仍能区分。
  for (const auto &pellet : feedingAnimation.pellets()) {
    if (!pellet.visible || pellet.y <= 0) continue;
    const int x = int(pellet.x), y = int(pellet.y);
    canvas.drawCircle(x, y, 1, 0xfde9);
    canvas.drawPixel(x, y, 0xfde9);
  }
}

void renderFrame(uint32_t now, uint64_t monotonic) {
  const float dt = fminf((now - lastFrame) / 1000.f, .15f);
  const float seconds = now / 1000.f;
  lastFrame = now;
  // 两种巡游正弦均在此周期完整回环，长时间运行仍保留帧间精度。
  constexpr float cycle = 125.663706f;
  swimClock += dt;
  if (swimClock >= cycle) swimClock -= cycle;

  const auto frame = reef::frame();
  if (!frame) {
    canvas.fillScreen(BLACK);
    return;
  }
  const auto farm = reef::farm::visual();
  if (frame != renderedFrame || !sameFarmArt(renderedFarm.get(), farm.get())) {
    prepareFishArt(*frame, farm.get());
    prepareWater(*frame, farm.get());
    prepareDecorations(*frame);
  }
  if (farm != renderedFarm) syncFarmFish(farm.get());
  renderedFrame = frame;
  renderedFarm = farm;
  const auto *background = frame->background.data();
  canvas.beginIndexed2x(renderPalette.bytes, background, renderPalette.colors);
  for (size_t i = 0; i < frame->objects.size(); ++i)
    canvas.drawContactShadow(objectShadows[i], background, softShades.data(), contactShades.data());
  if (farm) drawFarmFish(*frame, monotonic, dt);
  else drawFish(*frame, now, dt);
  drawBubbles(dt, seconds);
}
}  // namespace

extern "C" void app_main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("REEF_CORAL ESP-IDF boot\n");
  setupScene();
  unsigned windowFrames = 0, renderUs = 0, spiUs = 0, peakRenderUs = 0, peakSpiUs = 0;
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
    // 同一窗口统计合成与 LCD/SPI 刷屏，便于用串口比较 0、1、6 条在缸鱼。
    const int64_t drawAt = esp_timer_get_time();
    renderFrame(now, monotonic);
    const int64_t pushAt = esp_timer_get_time();
    canvas.push();
    const unsigned drawElapsed = pushAt - drawAt, pushElapsed = esp_timer_get_time() - pushAt;
    renderUs += drawElapsed;
    spiUs += pushElapsed;
    peakRenderUs = std::max(peakRenderUs, drawElapsed);
    peakSpiUs = std::max(peakSpiUs, pushElapsed);
    ++windowFrames;
    ++frames;
    if (now - lastLog > 5000) {
      lastLog = now;
      std::printf("REEF_CORAL alive frames=%lu uptime=%lu freeheap=%lu minheap=%lu "
                  "render_us=%u render_peak_us=%u spi_us=%u spi_peak_us=%u fish_bubbles=%lu\n",
                  (unsigned long)frames, (unsigned long)now, (unsigned long)esp_get_free_heap_size(),
                  (unsigned long)esp_get_minimum_free_heap_size(), renderUs / windowFrames, peakRenderUs,
                  spiUs / windowFrames, peakSpiUs, (unsigned long)fishBubblesEmitted);
      windowFrames = renderUs = spiUs = peakRenderUs = peakSpiUs = 0;
    }
  }
}
