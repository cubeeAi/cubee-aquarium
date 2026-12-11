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
reef::Palette farmPalette;
static_assert(W == reef::kBackgroundSide * 2 && H == reef::kBackgroundSide * 2);
// 240×240 的实体屏通过棱镜观看，给游鱼保留足够的显示尺寸。
constexpr int kJuvenileDisplayWidth = 28;
constexpr int kAdultDisplayWidth = 56;

uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// 限定场景内的有界随机数，范围左闭右开。
int randomBetween(int low, int high) {
  return low + esp_random() % static_cast<uint32_t>(high - low);
}

// 游动轨迹使用屏幕中心点，背景切换和成长检查点复用鱼位。
std::array<reef::FishMotion, reef::kFish> sceneFish{};
std::array<uint32_t, reef::kFish> fishBubbles{};
struct FarmFish {
  uint64_t batch = 0;
  unsigned index = 0;
  size_t entry = 0;
  reef::FishMotion motion;
};
std::array<FarmFish, reef::kFish> farmFish{};

// 展示鱼借用布局的中间帧。养成鱼使用已经映射到当前背景色表的中间帧。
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
uint32_t lastFrame = 0, lastLog = 0, frames = 0;

/** 初始化屏幕和存档，并把开局展示鱼分散在不同起点及水层。 */
void setupScene() {
  canvas.init();
  lastFrame = nowMs();
  for (int i = 0; i < 3; ++i) {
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
    fishBubbles[i] = lastFrame + 1000 + 700 * i;
  }
  setupLocalControls();
  reef::prepare();
  reef::farm::prepare();
  reef::migrateStarterResources();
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

// 养成快照的时间、喂养和成长规则可以变化，仍共用同一精灵及色表。
bool sameFarmArt(const reef::farm::Visual *before, const reef::farm::Visual *after) {
  if (before == after) return true;
  if (!before || !after || before->batches.size() != after->batches.size()) return false;
  for (size_t i = 0; i < before->batches.size(); ++i) {
    const auto &a = before->batches[i], &b = after->batches[i];
    if (a.sprite != b.sprite || a.batch.resource.key != b.batch.resource.key) return false;
  }
  return true;
}

// 仅在切换布局或所用素材时准备原图索引。构建期间旧场景快照仍持有借给缓存的像素。
void prepareFishArt(const reef::Frame &frame, const reef::farm::Visual *farm) {
  struct Source {
    const uint8_t *neutral = nullptr;
    reef::FishProfile profile;
    reef::FishPixels mapped;
  };
  std::array<Source, reef::kFish> sources{};
  const size_t count = farm ? farm->batches.size() : frame.fish.size();
  if (farm) {
    farmPalette = frame.palette;
    for (size_t i = 0; i < count; ++i) {
      const auto &entry = farm->batches[i];
      if (!entry.sprite) continue;
      const auto &sprite = *entry.sprite;
      auto &source = sources[i];
      source.profile = reef::fishProfile(entry.batch.resource.key);
      // 背景和摆件保留已有色号，鱼的透明索引始终映射为 0。
      uint8_t map[256]{};
      for (int j = 1; j < sprite.palette.colors; ++j) {
        const uint16_t color = sprite.palette.bytes[j * 2] | (sprite.palette.bytes[j * 2 + 1] << 8);
        map[j] = farmPalette.map(color);
      }
      const auto *pixels = sprite.image.data();
      for (size_t j = 0; j < source.mapped.size(); ++j) source.mapped[j] = map[pixels[j]];
      source.neutral = source.mapped.data();
    }
  } else {
    for (size_t i = 0; i < count; ++i) {
      sources[i].neutral = frame.fish[i].image.data();
      sources[i].profile = reef::fishProfile(frame.fish[i].key);
    }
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
    if (farm) art.remapped = source.mapped;
    art.neutral = farm ? art.remapped.data() : source.neutral;
  }
  for (size_t i = 0; i < used.size(); ++i) {
    if (!used[i]) {
      fishCache[i].neutral = nullptr;
      fishCache[i].frames = {};
    }
  }
}

// 批次内的个体序号稳定。只给新投放、重新绑定或刚恢复可见素材的鱼分配出生位置。
void syncFarmFish(const reef::farm::Visual *farm) {
  std::array<FarmFish, reef::kFish> next{};
  if (farm) {
    size_t count = 0;
    const bool sameEpoch = renderedFarm && renderedFarm->epoch == farm->epoch;
    for (size_t entry = 0; entry < farm->batches.size(); ++entry) {
      const auto &visible = farm->batches[entry];
      if (!visible.sprite) continue;
      for (unsigned i = 0; i < unsigned(visible.batch.count); ++i) {
        auto &fish = next[count++];
        fish.batch = visible.batch.id;
        fish.index = i;
        fish.entry = entry;
        const auto prior = std::find_if(farmFish.begin(), farmFish.end(), [&](const FarmFish &other) {
          return other.batch == fish.batch && other.index == i;
        });
        if (sameEpoch && prior != farmFish.end()) {
          fish.motion = prior->motion;
          continue;
        }
        const uint32_t seed = uint32_t(fish.batch ^ (fish.batch >> 32)) * 2654435761U +
                              i * 2246822519U;
        fish.motion.start(36 + (seed >> 8) % 169, 41 + (seed >> 16) % 146, 12 + seed % 10,
                          (seed % 60) * .1f, seed & 1 ? reef::Facing::Left : reef::Facing::Right);
      }
    }
  }
  farmFish = next;
}

// 位置、压窄掉头和镜像共用同一朝向。屏幕高度继续由现有成长尺寸决定。
void drawSwimmer(const CachedFish &art, const reef::FishMotion &motion, int width) {
  const int drawWidth = motion.drawWidth(art.profile, width);
  canvas.drawScaled(art.frames.pixels(art.neutral, motion.tailPhase()), reef::kSpriteSide, reef::kSpriteSide,
                    int(motion.x) - drawWidth / 2, int(motion.y) - width / 2, drawWidth, width,
                    reef::mirrorFish(art.profile, motion.facing));
}

// 展示鱼接近时沿水层轻微避让。实体屏内掉头，避免离屏后从另一侧突然出现。
void drawFish(size_t count, uint32_t now, float dt) {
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
    drawSwimmer(art, motion, kAdultDisplayWidth);
    if (static_cast<int32_t>(now - fishBubbles[i]) < 0) continue;
    fishBubbles[i] = now + randomBetween(3500, 6000);
    float mouth = motion.x;
    if (art.profile.native != reef::Facing::Unknown)
      mouth += motion.drawWidth(art.profile, kAdultDisplayWidth) * .29f * static_cast<int>(motion.facing);
    for (auto &bubble : bubbles) if (!bubble.ambient && bubble.y < -4) {
      bubble = {mouth, motion.y, float(randomBetween(15, 23)), float(i), false};
      break;
    }
  }
}

// 喂食只消费已提交的视觉事件，成熟和捞鱼仍由鱼场状态决定。
void drawFarmFish(uint64_t now, float dt) {
  const auto &feeding = renderedFarm->feeding;
  const uint64_t elapsed = now > renderedFarm->atMs ? now - renderedFarm->atMs : 0;
  std::array<reef::FeedingFish, reef::kFish> candidates{};
  for (size_t i = 0; i < farmFish.size() && farmFish[i].batch; ++i) {
    const auto &fish = farmFish[i];
    if (std::find(feeding.batches.begin(), feeding.batches.end(), fish.batch) != feeding.batches.end())
      candidates[i] = {fish.batch, fish.index, fish.motion.x, fish.motion.y};
  }
  feedingAnimation.update(renderedFarm->epoch, feeding.id, feeding.atMs, now, candidates);

  for (auto &fish : farmFish) {
    if (!fish.batch) break;
    const auto &batch = renderedFarm->batches[fish.entry].batch;
    const auto &art = fishCache[fishArtSlots[fish.entry]];
    const int width = batch.widthAt(elapsed, kJuvenileDisplayWidth, kAdultDisplayWidth);
    auto *food = feedingAnimation.target(fish.batch, fish.index, fish.motion);
    fish.motion.advance(art.profile, width, swimClock, dt, food);
    drawSwimmer(art, fish.motion, width);
  }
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
  if (frame != renderedFrame || !sameFarmArt(renderedFarm.get(), farm.get()))
    prepareFishArt(*frame, farm.get());
  if (farm != renderedFarm) syncFarmFish(farm.get());
  renderedFrame = frame;
  renderedFarm = farm;
  const auto &palette = farm ? farmPalette : frame->palette;
  canvas.beginIndexed2x(palette.bytes, frame->background.data(), palette.colors);
  for (const auto &prop : frame->objects)
    canvas.drawIndexed2x(prop.image.pixels.data(), prop.x, prop.y,
                         prop.image.width, prop.image.height, false);
  drawBubbles(dt, seconds);
  if (farm) drawFarmFish(monotonic, dt);
  else drawFish(frame->fish.size(), now, dt);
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
                  "render_us=%u render_peak_us=%u spi_us=%u spi_peak_us=%u\n",
                  (unsigned long)frames, (unsigned long)now, (unsigned long)esp_get_free_heap_size(),
                  (unsigned long)esp_get_minimum_free_heap_size(), renderUs / windowFrames, peakRenderUs,
                  spiUs / windowFrames, peakSpiUs);
      windowFrames = renderUs = spiUs = peakRenderUs = peakSpiUs = 0;
    }
  }
}
