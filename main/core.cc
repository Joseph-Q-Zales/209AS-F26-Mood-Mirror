#include "core.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace mood {
Scene baseline_scene() { return {0, 0, 0, 255, true}; }
Scene expression_scene(Expression expression) {
  // Inside Out-inspired palette; neutral is an accepted model class.
  switch (expression) {
    case Expression::Angry: return {255, 0, 0, 0, false};
    case Expression::Happy: return {255, 255, 0, 0, false};
    case Expression::Sad: return {0, 0, 255, 0, false};
    case Expression::Surprised: return {160, 0, 255, 0, false};
    case Expression::Neutral: return baseline_scene();
  }
  return baseline_scene();
}
Scene strip_scene(Scene scene, uint8_t yellow_green) {
  if (!scene.baseline && scene.r == 255 && scene.g == 255 && scene.b == 0 && scene.w == 0)
    scene.g = yellow_green;
  return scene;
}
bool classify(const Scores& scores, Confidence confidence, Expression* selected) {
  if (!std::isfinite(confidence.min_score) || !std::isfinite(confidence.min_margin) ||
      confidence.min_score < 0 || confidence.min_score > 1 ||
      confidence.min_margin < 0 || confidence.min_margin > 1) return false;
  float sum = 0, best = -1, second = -1;
  size_t winner = 0;
  for (size_t i = 0; i < scores.size(); ++i) {
    float value = scores[i];
    if (!std::isfinite(value) || value < 0 || value > 1) return false;
    sum += value;
    if (value > best) { second = best; best = value; winner = i; }
    else if (value > second) second = value;
  }
  if (std::fabs(sum - 1.0f) > 0.02f || best < confidence.min_score ||
      best - second < confidence.min_margin) return false;
  if (selected) *selected = static_cast<Expression>(winner);
  return true;
}
Controller::Controller(Config config) : config_(config), scene_(baseline_scene()) {}
uint64_t Controller::photo() {
  if (worker_busy()) return 0;
  if (++generation_ == 0) ++generation_;
  worker_generation_ = generation_;
  busy_ = true;
  return generation_;
}
void Controller::reset() {
  if (++generation_ == 0) ++generation_;
  busy_ = false;
  scene_ = baseline_scene();
}
bool Controller::complete(uint64_t generation, const Scores& scores, bool accepted) {
  if (!generation || generation != worker_generation_) return false;
  worker_generation_ = 0;
  if (generation != generation_) return false;
  busy_ = false;
  Expression selected;
  if (!accepted || !classify(scores, config_.confidence, &selected)) return false;
  scene_ = expression_scene(selected);
  return true;
}
Frame pack_frame(const Scene& scene, const PixelConfig& c) {
  auto nonnegative = [](float x) { return std::isfinite(x) && x >= 0; };
  if (!nonnegative(c.max_brightness) || c.max_brightness > 1 ||
      !nonnegative(c.max_current_ma) || !nonnegative(c.idle_ma_per_pixel) ||
      !nonnegative(c.channel_ma) ||
      c.strip_pixels > (std::numeric_limits<size_t>::max() / 3) ||
      c.jewel_pixels > ((std::numeric_limits<size_t>::max() - c.strip_pixels * 3) / 4))
    return {{}, 0, false, false};
  Frame frame{std::vector<uint8_t>(c.strip_pixels * 3 + c.jewel_pixels * 4, 0), 0, false};
  const double idle = (static_cast<double>(c.strip_pixels) + c.jewel_pixels) * c.idle_ma_per_pixel;
  const double full = (scene.baseline ? c.jewel_pixels * static_cast<double>(scene.w)
      : c.strip_pixels * static_cast<double>(int(scene.r) + scene.g + scene.b)) * c.channel_ma / 255.0;
  double scale = c.max_brightness;
  if (full > 0) scale = std::min(scale, std::max(0.0, (c.max_current_ma - idle) / full));
  auto channel = [scale](uint8_t value) { return static_cast<uint8_t>(std::floor(value * scale)); };
  if (scene.baseline) {
    for (size_t i = 0; i < c.jewel_pixels; ++i) frame.bytes[c.strip_pixels * 3 + i * 4 + 3] = channel(scene.w);
  } else {
    for (size_t i = 0; i < c.strip_pixels; ++i) {
      frame.bytes[i * 3] = channel(c.strip_order == RgbOrder::GRB ? scene.g : scene.r);
      frame.bytes[i * 3 + 1] = channel(c.strip_order == RgbOrder::GRB ? scene.r : scene.g);
      frame.bytes[i * 3 + 2] = channel(scene.b);
    }
  }
  double channel_total = 0;
  for (auto value : frame.bytes) channel_total += value;
  frame.estimated_current_ma = idle + channel_total * c.channel_ma / 255.0;
  frame.idle_exceeds_budget = idle > c.max_current_ma;
  return frame;
}
Frame pack_capture_frame(const PixelConfig& config, float jewel_brightness) {
  auto result = pack_frame({255,255,255,0,false}, config);
  auto jewel_config = config;
  jewel_config.max_brightness = jewel_brightness;
  const auto jewels = pack_frame(baseline_scene(), jewel_config);
  if (!result.valid || !jewels.valid) return {{},0,false,false};
  std::copy(jewels.bytes.begin()+config.strip_pixels*3, jewels.bytes.end(),
            result.bytes.begin()+config.strip_pixels*3);
  const double idle = (config.strip_pixels+config.jewel_pixels)*config.idle_ma_per_pixel;
  double active = 0;
  for (auto byte : result.bytes) active += byte*config.channel_ma/255.0;
  if (active > 0 && idle+active > config.max_current_ma) {
    const double scale = std::max(0., (config.max_current_ma-idle)/active);
    for (auto &byte : result.bytes) byte = static_cast<uint8_t>(std::floor(byte*scale));
  }
  result.estimated_current_ma = idle;
  for (auto byte : result.bytes) result.estimated_current_ma += byte*config.channel_ma/255.0;
  return result;
}
}  // namespace mood
