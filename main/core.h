#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mood {
// Model output order is part of the selected model's interface.
enum class Expression : size_t { Happy, Sad, Angry, Surprised, Neutral };
using Scores = std::array<float, 5>;
struct Scene { uint8_t r, g, b, w; bool baseline; };
struct Confidence { float min_score = 0.60f; float min_margin = 0.15f; };
struct Config { Confidence confidence; };
/** Return the white-Jewel baseline.
 * Returns
 * -------
 * Scene
 *     RGB off and white fully requested before power limits.
 */
Scene baseline_scene();
/** Return the Inside Out-inspired palette entry.
 * Parameters
 * ----------
 * expression : Expression
 *     Accepted trained class.
 * Returns
 * -------
 * Scene
 *     Requested color; neutral returns baseline as a standalone palette entry.
 *     Accepted neutral returns to the steady white baseline.
 */
Scene expression_scene(Expression expression);
// Sample 4 of the seven-step strip calibration. HA uses the logical scene.
constexpr uint8_t happy_strip_green = 160;
/** Apply the strip’s yellow calibration to a logical scene.
 *
 * Parameters
 * ----------
 * scene : Scene
 *     Unscaled logical color.
 * yellow_green : uint8_t
 *     Green channel for a yellow strip scene.
 *
 * Returns
 * -------
 * Scene
 *     Calibrated strip color.
 */
Scene strip_scene(Scene scene, uint8_t yellow_green = happy_strip_green);
/** Select a class from probability scores.
 * Parameters
 * ----------
 * scores : Scores
 *     Finite probabilities in trained class order, summing approximately to one.
 * confidence : Confidence
 *     Provisional, configurable minimum winning score and runner-up margin.
 * selected : Expression*
 *     Receives accepted class; may be null.
 * Returns
 * -------
 * bool
 *     True only for a valid, confident result.
 */
bool classify(const Scores& scores, Confidence confidence, Expression* selected);

// Single control-task owner; methods are deliberately not thread safe.
class Controller {
 public:
  /** Create a baseline controller.
   * Parameters
   * ----------
   * config : Config
   *     Confidence policy; invalid thresholds reject every result.
   */
  explicit Controller(Config config = {});
  /** Start one attempt.
   * Returns
   * -------
   * uint64_t
   *     Nonzero generation, or zero while the worker is occupied.
   */
  uint64_t photo();
  /** Restore baseline immediately and invalidate the generation.
   * Notes
   * -----
   * A canceled worker retains its resource slot until its matching completion.
   */
  void reset();
  /** Release the worker and optionally apply its result.
   * Parameters
   * ----------
   * generation : uint64_t
   *     Original photo token, including for canceled/error attempts.
   * scores : Scores
   *     Probabilities; ignored when accepted is false.
   * accepted : bool
   *     False for camera, face-detection, or model errors.
   * Returns
   * -------
   * bool
   *     True when an uncanceled, confident result was accepted. Neutral restores
   *     baseline; rejected and stale results preserve the current scene.
   */
  bool complete(uint64_t generation, const Scores& scores, bool accepted = true);
  /** Query visible processing state.
   * Returns
   * -------
   * bool
   *     False immediately after reset, even while canceled work finishes.
   */
  bool busy() const { return busy_; }
  /** Query capture resource ownership.
   * Returns
   * -------
   * bool
   *     True until the worker completes, including canceled work.
   */
  bool worker_busy() const { return worker_generation_ != 0; }
  /** Read the current cancellation token.
   * Returns
   * -------
   * uint64_t
   *     Generation advanced by every accepted Photo request and Reset.
   */
  uint64_t generation() const { return generation_; }
  /** Read desired displayed lighting.
   * Returns
   * -------
   * const Scene&
   *     Current baseline or accepted supportive scene.
   */
  const Scene& scene() const { return scene_; }
 private:
  Config config_;
  Scene scene_;
  uint64_t generation_ = 0, worker_generation_ = 0;
  bool busy_ = false;
};

enum class RgbOrder { GRB, RGB };
enum class RgbwOrder { GRBW, RGBW };
struct PixelConfig {
  size_t strip_pixels = 100;
  size_t jewel_pixels = 14;
  RgbOrder strip_order = RgbOrder::GRB;
  RgbwOrder jewel_order = RgbwOrder::GRBW;
  float max_brightness = 0.10f;
  float max_current_ma = 1000.0f;
  float idle_ma_per_pixel = 1.0f;
  float channel_ma = 20.0f;
};
struct Frame { std::vector<uint8_t> bytes; float estimated_current_ma; bool idle_exceeds_budget; bool valid = true; };
/** Pack the mixed-format data chain, applying brightness and current limits.
 * Parameters
 * ----------
 * scene : Scene
 *     Baseline drives only Jewel white; active scenes drive only strip RGB.
 * config : PixelConfig
 *     Physical counts/order and conservative configurable electrical estimates.
 * Returns
 * -------
 * Frame
 *     Raw bytes, estimated LED current, and an unsatisfiable idle-budget flag.
 *     Estimates exclude ESP32/camera/network consumption; reserve that externally.
 */
Frame pack_frame(const Scene& scene, const PixelConfig& config = {});
// Capture-only white on both groups with their separate brightness caps and one
// shared current budget. Reuses pack_frame; never sends this cue to HA.
/** Pack white capture illumination for the strip and Jewels.
 *
 * Parameters
 * ----------
 * config : PixelConfig
 *     Chain layout and electrical limits.
 * jewel_brightness : float
 *     Requested Jewel white intensity as a fraction of full output.
 *
 * Returns
 * -------
 * Frame
 *     Packed bytes and shared current estimate.
 */
Frame pack_capture_frame(const PixelConfig& config, float jewel_brightness);
}  // namespace mood
