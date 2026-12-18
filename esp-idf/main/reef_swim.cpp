#include "reef_swim.h"

#include <algorithm>
#include <cmath>
#include <new>

namespace reef {
namespace {
constexpr auto Left = Facing::Left, Right = Facing::Right, Unknown = Facing::Unknown;
constexpr auto Stroke = SwimStyle::Stroke, Hover = SwimStyle::Hover, Glide = SwimStyle::Glide;

// 与 C 端 aquariumSwimProfiles.json 同源，每个原创体型的十种配色共享一份参数。
struct ProfileEntry {
  std::string_view key;
  FishProfile profile;
};
constexpr ProfileEntry kShapes[] = {
    {"reef-darter", {Left, Stroke, 10}}, {"discfin", {Left, Stroke, 10}},
    {"pocket-puffer", {Left, Hover, 11}}, {"lantern-goby", {Left, Stroke, 10}},
    {"stream-tuna", {Left, Stroke, 10}}, {"sailfin", {Left, Stroke, 10}},
    {"lace-butterfly", {Left, Stroke, 10}}, {"crown-perch", {Left, Stroke, 11}},
    {"ribbon-eel", {Left, Stroke, 6}}, {"barbel-cat", {Left, Stroke, 10}},
    {"longnose", {Left, Stroke, 10}}, {"sand-skate", {Left, Glide, 0}},
    {"rock-trigger", {Left, Stroke, 11}}, {"cave-grouper", {Left, Stroke, 11}},
    {"reef-shark", {Left, Stroke, 10}}, {"surge-fin", {Left, Stroke, 10}},
    {"seahorse", {Left, Hover, 0}},
};
constexpr std::string_view kColors[] = {
    "amber", "jade", "brine", "ember", "indigo", "moss", "orchid", "sun", "ice", "night",
};
// 独立素材按 RIP1 原图登记。未知朝向保留原图，也可以走专用轨迹。
constexpr ProfileEntry kIndividuals[] = {
    {"8x8fish00", {Right, Stroke, 10}}, {"8x8fish01", {Right, Stroke, 10}},
    {"8x8fish02", {Right, Stroke, 10}}, {"8x8fish03", {Right, Stroke, 10}},
    {"8x8fish04", {Right, Stroke, 10}}, {"8x8fish05", {Right, Stroke, 10}},
    {"8x8fish07", {Right, Stroke, 10}}, {"clownfish", {Left, Stroke, 10}},
    {"atlantic-blue-tang", {Left, Stroke, 10}}, {"emperor-angelfish", {Left, Stroke, 11}},
    {"green-chromis", {Left, Stroke, 10}}, {"lionfish", {Left, Stroke, 0}},
    {"mini-seahorse", {Right, Hover, 0}}, {"raccoon-butterflyfish", {Left, Stroke, 11}},
    {"yellow-boxfish", {Left, Stroke, 10}}, {"yellow-tang", {Left, Stroke, 10}},
    {"fish-big", {Right, Stroke, 10}}, {"fish-dart", {Right, Stroke, 10}},
    {"fish", {Right, Stroke, 11}}, {"kenney-fish-blue", {Right, Stroke, 10}},
    {"kenney-fish-green", {Right, Stroke, 10}}, {"kenney-fish-orange", {Right, Stroke, 10}},
    {"kenney-fish-pink", {Right, Stroke, 10}}, {"kenney-fish-red", {Right, Stroke, 10}},
    {"bas-stingray-1", {Unknown, Glide, 0}},
};
constexpr float kTurnSeconds = .18f;
constexpr float kBiteSeconds = .27f;
constexpr float kFullTurn = 6.2831853f;

float sign(Facing facing) { return static_cast<int>(facing); }

// 以八邻域统计鱼身。像素画允许对角相接，摆尾不能让原先相连的部分脱落。
size_t connectedBody(const uint8_t *pixels) {
  constexpr int side = kSpriteSide;
  std::array<bool, side * side> visited{};
  std::array<uint8_t, side * side> queue{};
  size_t largest = 0;
  for (int start = 0; start < side * side; ++start) {
    if (!pixels[start] || visited[start]) continue;
    size_t count = 1;
    queue[0] = start;
    visited[start] = true;
    for (size_t i = 0; i < count; ++i) {
      const int x = queue[i] % side, y = queue[i] / side;
      for (int ny = std::max(0, y - 1); ny <= std::min(side - 1, y + 1); ++ny) {
        for (int nx = std::max(0, x - 1); nx <= std::min(side - 1, x + 1); ++nx) {
          const int pixel = ny * side + nx;
          if (pixels[pixel] && !visited[pixel]) {
            queue[count++] = pixel;
            visited[pixel] = true;
          }
        }
      }
    }
    largest = std::max(largest, count);
  }
  return largest;
}

// 保持原生朝向，按列推移尾部。限制可见像素的位移范围，避免裁掉触边的尾尖。
void bendTail(FishPixels &frame, const uint8_t *source, FishProfile profile, int amount) {
  frame.fill(0);
  constexpr int side = kSpriteSide;
  for (int x = 0; x < side; ++x) {
    const int column = profile.native == Right ? side - 1 - x : x;
    int shift = 0;
    if (column >= profile.tailRoot) {
      int top = 0, bottom = side - 1;
      while (top < side && !source[top * side + x]) ++top;
      while (bottom >= 0 && !source[bottom * side + x]) --bottom;
      if (top == side) continue;
      const float ratio = float(column - profile.tailRoot + 1) / (side - profile.tailRoot);
      // 与 C 端 Math.round 一致，负向的半整数也向上取整。
      const int bend = int(floorf(amount * ratio * sqrtf(ratio) + .5f));
      shift = std::clamp(bend, -top, side - 1 - bottom);
    }
    for (int y = std::max(0, -shift); y < std::min(side, side - shift); ++y)
      frame[(y + shift) * side + x] = source[y * side + x];
  }
}
}  // namespace

// 后缀限定为实际发布的配色，额外发行的同名前缀素材需单独登记。
FishProfile fishProfile(std::string_view key) {
  const auto split = key.rfind('-');
  if (split != key.npos && std::find(std::begin(kColors), std::end(kColors), key.substr(split + 1)) !=
                               std::end(kColors)) {
    const auto shape = key.substr(0, split);
    for (const auto &entry : kShapes) if (entry.key == shape) return entry.profile;
  }
  for (const auto &entry : kIndividuals) if (entry.key == key) return entry.profile;
  return {};
}

// 巡游、追食、回游均比较实际朝向与素材的原生朝向。
bool mirrorFish(FishProfile profile, Facing facing) {
  return profile.native != Unknown && profile.native != facing;
}

void FishFrames::prepare(const uint8_t *neutral, FishProfile profile) {
  if (!profile.tailRoot || profile.tailRoot >= kSpriteSide || profile.native == Unknown) {
    tails_.reset();
    return;
  }
  // 只有可见素材申请四帧。堆不足时仍保留朝向与游动轨迹。
  if (!tails_) tails_.reset(new (std::nothrow) std::array<FishPixels, 4>);
  if (!tails_) return;
  constexpr int amounts[] = {-2, -1, 1, 2};
  const size_t body = connectedBody(neutral);
  for (size_t i = 0; i < tails_->size(); ++i) {
    auto &frame = (*tails_)[i];
    bendTail(frame, neutral, profile, amounts[i]);
    if (connectedBody(frame.data()) >= body) continue;
    // 先减小摆尾幅度，细尾仍断开时沿用中间帧。原图已存在的分离饰像继续保留。
    bendTail(frame, neutral, profile, amounts[i] < 0 ? -1 : 1);
    if (connectedBody(frame.data()) < body) std::copy_n(neutral, frame.size(), frame.begin());
  }
}

const uint8_t *FishFrames::pixels(const uint8_t *neutral, unsigned phase) const {
  if (!tails_ || phase == 2 || phase > 4) return neutral;
  return (*tails_)[phase < 2 ? phase : phase - 1].data();
}

// 生成稳定的出生水层和错开的摆尾相位，新鱼从当前巡游方向渐入动作。
void FishMotion::start(float centerX, float centerY, float pace, float offset, Facing direction) {
  *this = {};
  x = centerX;
  y = homeY = centerY;
  speed = pace;
  phase = stroke = offset;
  vx = pace * sign(direction);
  facing = cruise = direction;
}

void FishMotion::advance(FishProfile profile, int width, float clock, float dt,
                         FoodPellet *food, float depthBias) {
  const float edge = width * .5f + 8;
  if (x <= edge + 7) cruise = Right;
  if (x >= kWidth - edge - 7) cruise = Left;
  const bool gliding = profile.style == Glide;
  const bool hovering = profile.style == Hover;
  const float energy = (1 + cosf(clock * 1.9f + phase)) * .5f;
  const float pace = gliding ? .84f : hovering ? .18f + .72f * energy * energy * energy :
                                               .50f + .84f * energy * energy;
  const float depth = (gliding ? 12 : hovering ? 5 : 7) * sinf(clock * .85f + phase);
  float targetX = speed * pace * sign(cruise);
  float targetY = std::clamp((homeY + depth - y) * 2 + depthBias, -14.f, 14.f);

  // 追食速度低于 C 端，给实体屏留出看清转向和咬食的时间。
  // 嘴的位置从实际绘制的朝向和宽度算出。触到食物便暂停，之后保留速度状态接回巡游。
  const bool chasing = food && food->visible;
  if (chasing) {
    const float toFood = food->x - x;
    const Facing front = fabsf(toFood) > 2 ? (toFood < 0 ? Left : Right) : facing;
    const float mouth = profile.native == Unknown ? 0.f : drawWidth(profile, width) * .29f;
    const float dx = toFood - mouth * sign(front), dy = food->y - y;
    if (fabsf(dx) < 4 && fabsf(dy) < 4 && (mouth == 0 || front == facing)) {
      food->visible = false;
      bite = kBiteSeconds;
    } else {
      targetX = std::clamp(dx * 3, -34.f, 34.f);
      targetY = std::clamp(dy * 3, -32.f, 32.f);
    }
  }
  if (bite > 0) {
    bite = std::max(0.f, bite - dt);
    targetX = targetY = vx = vy = 0;
  }

  // 用真实位移更新朝向。贴边、悬停或啄食时保留上一帧，避免鱼头反复抖动。
  const float ease = std::min(1.f, dt * (chasing ? 7 : 6));
  vx += (targetX - vx) * ease;
  vy += (targetY - vy) * ease;
  const float prevX = x, half = width * .5f;
  x = std::clamp(x + vx * dt, edge, kWidth - edge);
  y = std::clamp(y + vy * dt, half + 6, kHeight - half - 17);
  const float dx = x - prevX;
  const Facing next = fabsf(dx) > .05f ? (dx < 0 ? Left : Right) : facing;
  turn = next != facing ? kTurnSeconds : std::max(0.f, turn - dt);
  facing = next;

  if (targetX != 0 || targetY != 0) {
    stroke += dt * (chasing ? 11 : 4 + 6 * energy);
    if (stroke >= kFullTurn) stroke -= kFullTurn;
  }
}

int FishMotion::drawWidth(FishProfile profile, int width) const {
  return profile.native == Unknown ? width : int(width * (1 - .10f * turn / kTurnSeconds) + .5f);
}

unsigned FishMotion::tailPhase() const {
  return 2 + int(floorf(2 * sinf(stroke) + .5f));
}

}  // namespace reef
