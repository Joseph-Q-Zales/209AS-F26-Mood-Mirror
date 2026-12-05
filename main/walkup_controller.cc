#include "walkup_controller.h"

#include <algorithm>
#include <cmath>

namespace mood {
namespace {
constexpr int64_t neutral_hold_us = 5000000;
constexpr int64_t departure_us = 2000000;
constexpr uint32_t scene_fade_us = 500000;
constexpr uint32_t band_entrance_us = 100000;
constexpr int64_t frame_us = 50000;
constexpr int64_t band_period_us = 1000000;
constexpr float idle_strip_brightness = 0.03f;
constexpr float idle_jewel_brightness = 0.35f;
constexpr float band_peak_brightness = 0.50f;
constexpr float maximum_expression_brightness = 0.75f;
constexpr float maximum_capture_brightness = 0.20f;
constexpr float maximum_current_ma = 2650.0f;
constexpr Scene warm{255, 112, 38, 0, false};

/** Compare the visual state and any active expression.
 *
 * Parameters
 * ----------
 * first, second : WalkupScene
 *     Scene targets to compare.
 *
 * Returns
 * -------
 * bool
 *     True when both targets select the same visual and relevant expression.
 */
bool same_scene(WalkupScene first, WalkupScene second) {
    return first.visual == second.visual &&
           ((first.visual != WalkupVisual::Expression && first.visual != WalkupVisual::ChangeBand) ||
            first.expression == second.expression);
}
}  // namespace

void WalkupController::advance_generation() {
    if (++generation_ == 0) ++generation_;
}

bool WalkupController::finish_lap(int64_t now_us) {
    if (lighting_.visual != WalkupVisual::ChangeBand) return false;
    if (!lap_started_) lap_started_ = now_us;
    if (now_us - *lap_started_ < band_period_us) return false;
    lighting_.visual = WalkupVisual::Expression;
    lap_started_.reset();
    return true;
}

void WalkupController::clear_tracking() {
    displayed_.reset();
    lap_started_.reset();
    missing_since_.reset();
    neutral_since_.reset();
}

void WalkupController::buttons(bool photo, bool reset) {
    if (!photo && !reset) return;
    // Either button leaves power-on White via the usual White-to-Walk-up transition.
    if (awaiting_first_press_ || reset) {
        awaiting_first_press_ = false;
        advance_generation();
        picture_pending_ = false;
        clear_tracking();
        mode_ = mode_ == WalkupMode::White ? WalkupMode::Walkup : WalkupMode::White;
        lighting_ = {mode_ == WalkupMode::White ? WalkupVisual::White : WalkupVisual::Idle};
        return;
    }
    if (picture_pending_ ||
        (worker_.picture && worker_.generation == generation_)) return;

    advance_generation();
    picture_pending_ = true;
    mode_ = WalkupMode::Picture;
    clear_tracking();
    if (lighting_.visual == WalkupVisual::Band) lighting_ = {WalkupVisual::Idle};
    if (lighting_.visual == WalkupVisual::ChangeBand) lighting_.visual = WalkupVisual::Expression;
}

WalkupRequest WalkupController::start() {
    if (worker_busy() || mode_ == WalkupMode::White ||
        (mode_ == WalkupMode::Picture && !picture_pending_)) return {};

    advance_generation();
    worker_ = {generation_, picture_pending_};
    picture_pending_ = false;
    return worker_;
}

void WalkupController::face(uint64_t generation) {
    if (!generation || generation != generation_ || generation != worker_.generation ||
        mode_ != WalkupMode::Walkup) return;

    missing_since_.reset();
    if (!displayed_) lighting_ = {WalkupVisual::Band};
}

bool WalkupController::complete(uint64_t generation, const Scores& scores, bool ok, bool no_face,
                                int64_t now_us) {
    if (!generation || generation != worker_.generation) return false;
    worker_ = {};
    if (generation != generation_) return false;

    if (mode_ == WalkupMode::Walkup) {
        if (no_face) {
            neutral_since_.reset();
            if (!missing_since_) missing_since_ = now_us;
            else if (now_us - *missing_since_ >= departure_us) {
                clear_tracking();
                lighting_ = {WalkupVisual::Idle};
            }
            return false;
        }
        // A valid classification also confirms a face if its early event was
        // overtaken by completion. A failed sample provides no departure evidence.
        if (ok) {
            missing_since_.reset();
            if (!displayed_) lighting_ = {WalkupVisual::Band};
        }
    }

    Expression selected;
    if (!ok || !classify(scores, config_.confidence, &selected)) {
        neutral_since_.reset();
        return false;
    }

    if (mode_ == WalkupMode::Walkup && displayed_) {
        if (selected == *displayed_) {
            neutral_since_.reset();
            return false;
        }
        if (selected == Expression::Neutral) {
            if (!neutral_since_) neutral_since_ = now_us;
            if (now_us - *neutral_since_ < neutral_hold_us) return false;
        } else {
            neutral_since_.reset();
            if (lighting_.visual == WalkupVisual::ChangeBand) return false;
            lighting_ = {WalkupVisual::ChangeBand, selected, *displayed_};
            displayed_ = selected;
            return true;
        }
    }

    displayed_ = selected;
    lighting_ = {WalkupVisual::Expression, selected};
    neutral_since_.reset();
    return true;
}

WalkupRenderer::WalkupRenderer(PixelConfig config, float jewel_brightness,
                               float capture_strip_brightness)
    : config_(config),
      jewel_brightness_(jewel_brightness),
      capture_strip_brightness_(capture_strip_brightness),
      frame_(pack_frame({}, config)) {
    frame_.valid = frame_.valid && std::isfinite(jewel_brightness_) &&
                   jewel_brightness_ >= 0 && jewel_brightness_ <= 1 &&
                   std::isfinite(capture_strip_brightness_) && capture_strip_brightness_ >= 0;
    if (!frame_.valid) return;

    config_.max_brightness = std::min(config_.max_brightness, maximum_expression_brightness);
    config_.max_current_ma = std::min(config_.max_current_ma, maximum_current_ma);
    capture_strip_brightness_ = std::min(capture_strip_brightness_, maximum_capture_brightness);
    target_.resize(frame_.bytes.size());
    fade_from_.resize(frame_.bytes.size());
    shown_.resize(frame_.bytes.size());
}

Scene WalkupRenderer::strip_expression(Expression emotion) const {
    return strip_scene(expression_scene(emotion), yellow_green_);
}

void WalkupRenderer::draw(WalkupScene target, CaptureLighting::Phase capture, int64_t now_us) {
    Scene color{};
    float strip_level = config_.max_brightness;
    if (capture == CaptureLighting::Phase::Idle) {
        switch (target.visual) {
            case WalkupVisual::Idle:
            case WalkupVisual::Band:
                color = warm;
                break;
            case WalkupVisual::ChangeBand:
                color = strip_expression(target.previous);
                break;
            case WalkupVisual::Expression:
                color = strip_expression(target.expression);
                break;
            case WalkupVisual::White:
                color = baseline_scene();
                break;
        }
    } else if (capture == CaptureLighting::Phase::White ||
               capture == CaptureLighting::Phase::Exposure) {
        color = {255, 255, 255, 255, false};
        strip_level = capture_strip_brightness_;
    }

    const bool moving_band = capture == CaptureLighting::Phase::Idle &&
                             target.visual == WalkupVisual::Band;
    const bool idle_glow = capture == CaptureLighting::Phase::Idle &&
                           target.visual == WalkupVisual::Idle;
    const bool changing = capture == CaptureLighting::Phase::Idle && target.visual == WalkupVisual::ChangeBand;
    const Scene next_color = changing ? strip_expression(target.expression) : color;
    const float center = (moving_band || changing) ?
        static_cast<float>((now_us - band_start_) % band_period_us) / band_period_us : 0.0f;
    const bool green_first = config_.strip_order == RgbOrder::GRB;
    for (size_t i = 0; i < config_.strip_pixels; ++i) {
        float level = strip_level;
        Scene pixel = color;
        if (moving_band || changing) {
            const float position = static_cast<float>(i) / config_.strip_pixels;
            const float distance = std::fabs(position - center);
            const float wrapped_distance = std::min(distance, 1.0f - distance);
            const float peak = std::max(0.0f, 1.0f - wrapped_distance / 0.22f);
            if (changing) {
                auto blend = [peak](uint8_t from, uint8_t to) {
                    return static_cast<uint8_t>(from + (int(to) - int(from)) * peak);
                };
                pixel.r = blend(color.r, next_color.r);
                pixel.g = blend(color.g, next_color.g);
                pixel.b = blend(color.b, next_color.b);
            } else {
                level = std::min(level, idle_strip_brightness + peak * (band_peak_brightness - idle_strip_brightness));
            }
        } else if (idle_glow) {
            level = std::min(level, idle_strip_brightness);
        }
        target_[i * 3] = static_cast<uint8_t>((green_first ? pixel.g : pixel.r) * level);
        target_[i * 3 + 1] = static_cast<uint8_t>((green_first ? pixel.r : pixel.g) * level);
        target_[i * 3 + 2] = static_cast<uint8_t>(pixel.b * level);
    }
    const auto white = idle_glow
        ? static_cast<uint8_t>(255 * std::min(idle_jewel_brightness, jewel_brightness_))
        : static_cast<uint8_t>(color.w * jewel_brightness_);
    for (size_t i = 0; i < config_.jewel_pixels; ++i) {
        target_[config_.strip_pixels * 3 + i * 4 + 3] = white;
    }
    limit_current();
}

void WalkupRenderer::limit_current() {
    const double idle = (static_cast<double>(config_.strip_pixels) + config_.jewel_pixels) *
                        config_.idle_ma_per_pixel;
    uint64_t total = 0;
    for (auto value : target_) total += value;
    const double active = static_cast<double>(total) * config_.channel_ma / 255.0;
    if (active > 0 && idle + active > config_.max_current_ma) {
        const double scale = std::max(0.0, (config_.max_current_ma - idle) / active);
        for (auto& value : target_) value = static_cast<uint8_t>(value * scale);
    }
}

bool WalkupRenderer::render(WalkupScene target, CaptureLighting::Phase capture, int64_t now_us) {
    if (!frame_.valid) return false;
    // Once the shutter has captured the JPEG, use the same local loading band
    // as hands-free recognition. The controller retains the held picture scene.
    if (capture == CaptureLighting::Phase::Processing) {
        target = {WalkupVisual::Band};
        capture = CaptureLighting::Phase::Idle;
    }
    const bool first = !initialized_;
    const bool retarget = first || capture != capture_ || !same_scene(target, scene_);
    const bool moving = capture == CaptureLighting::Phase::Idle &&
                        (target.visual == WalkupVisual::Band || target.visual == WalkupVisual::ChangeBand);
    if (retarget) {
        if (moving) {
            band_start_ = now_us;
        }
        // The capture cue has precise exposure timing. Crossfade all persistent
        // scenes, including the return from the cue.
        fading_ = !first && capture == CaptureLighting::Phase::Idle;
        if (fading_) {
            std::copy(shown_.begin(), shown_.end(), fade_from_.begin());
            if (target.visual == WalkupVisual::Band) {
                // The band entrance fades only the strip. Extinguish Jewels on its first frame.
                std::fill(fade_from_.begin() + config_.strip_pixels * 3, fade_from_.end(), 0);
            }
            fade_start_ = now_us;
        }
        scene_ = target;
        capture_ = capture;
        initialized_ = true;
    } else if ((!moving && !fading_) || now_us < next_frame_) {
        return false;
    }

    next_frame_ = now_us + frame_us;
    draw(target, capture, now_us);
    const uint32_t fade_us = moving ? band_entrance_us : scene_fade_us;
    const auto elapsed = static_cast<uint32_t>(
        std::clamp(now_us - fade_start_, int64_t(0), int64_t(fade_us)));
    bool changed = first;
    uint64_t total = 0;
    for (size_t i = 0; i < frame_.bytes.size(); ++i) {
        // Both endpoints are current-limited. Rounding down preserves the same
        // limit on their convex combination.
        const uint8_t value = fading_ ?
            (fade_from_[i] * (fade_us - elapsed) + target_[i] * elapsed) / fade_us : target_[i];
        changed |= frame_.bytes[i] != value;
        frame_.bytes[i] = value;
        total += value;
    }
    if (elapsed == fade_us) fading_ = false;
    const double idle = (static_cast<double>(config_.strip_pixels) + config_.jewel_pixels) *
                        config_.idle_ma_per_pixel;
    frame_.idle_exceeds_budget = idle > config_.max_current_ma;
    frame_.estimated_current_ma = idle + static_cast<double>(total) * config_.channel_ma / 255.0;
    return changed;
}

void WalkupRenderer::shown(int64_t) {
    if (!frame_.valid) return;
    std::copy(frame_.bytes.begin(), frame_.bytes.end(), shown_.begin());
}
}  // namespace mood
