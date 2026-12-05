#pragma once

#include <optional>

#include "capture_lighting.h"

namespace mood {
enum class WalkupMode { Walkup, Picture, White };
enum class WalkupVisual { Idle, Band, Expression, White, ChangeBand };

struct WalkupScene {
    WalkupVisual visual = WalkupVisual::Idle;
    Expression expression = Expression::Neutral;
    Expression previous = Expression::Neutral;
};

struct WalkupRequest {
    uint64_t generation = 0;
    bool picture = false;
};

// Owned by the control task. A canceled request occupies the worker slot until
// its completion arrives or the control task releases an undispatched request.
class WalkupController {
 public:
    /** Initialize the power-on White state.
     *
     * Parameters
     * ----------
     * config : Config
     *     Acceptance thresholds for expression scores.
     */
    explicit WalkupController(Config config = {}) : config_(config) {}
    /** Apply pending button presses to the interaction mode.
     *
     * Parameters
     * ----------
     * photo, reset : bool
     *     Presses observed since the last control iteration.
     */
    void buttons(bool photo, bool reset);
    /** Reserve the vision worker for an eligible capture.
     *
     * Returns
     * -------
     * WalkupRequest
     *     A zero generation indicates that no capture was scheduled.
     */
    WalkupRequest start();
    /** Show the recognition band on first detection in Walk-up.
     *
     * Parameters
     * ----------
     * generation : uint64_t
     *     Token of the request reporting the face.
     */
    void face(uint64_t generation);
    /** Release the matching worker and evaluate its classification.
     *
     * Parameters
     * ----------
     * generation : uint64_t
     *     Token assigned at dispatch.
     * scores : Scores
     *     Classifier probabilities in model order.
     * ok, no_face : bool
     *     Whether inference succeeded and whether detection found no face.
     * now_us : int64_t
     *     Monotonic control-task time in microseconds.
     *
     * Returns
     * -------
     * bool
     *     True when a new expression is accepted for display.
     */
    bool complete(uint64_t generation, const Scores& scores, bool ok, bool no_face,
                  int64_t now_us);
    /** Settle the expression after the change band completes its lap.
     *
     * Parameters
     * ----------
     * now_us : int64_t
     *     Monotonic control-task time in microseconds.
     *
     * Returns
     * -------
     * bool
     *     True on transition to the steady expression scene.
     */
    bool finish_lap(int64_t now_us);
    /** Read the selected interaction mode.
     *
     * Returns
     * -------
     * WalkupMode
     *     Current button-selected mode.
     */
    WalkupMode mode() const { return mode_; }
    /** Read the current visual target.
     *
     * Returns
     * -------
     * WalkupScene
     *     Visual phase and associated expressions.
     */
    WalkupScene lighting() const { return lighting_; }
    /** Read the current cancellation token.
     *
     * Returns
     * -------
     * uint64_t
     *     Identifier used to reject stale camera results.
     */
    uint64_t generation() const { return generation_; }
    /** Check the outstanding capture reservation.
     *
     * Returns
     * -------
     * bool
     *     True until the matching request is released.
     */
    bool worker_busy() const { return worker_.generation != 0; }

 private:
    /** Issue the next cancellation token, reserving zero for an empty request.
     */
    void advance_generation();
    /** Clear the held expression and the neutral, lap and departure timers.
     */
    void clear_tracking();

    Config config_;
    WalkupMode mode_ = WalkupMode::White;
    WalkupScene lighting_{WalkupVisual::White};
    bool awaiting_first_press_ = true;
    std::optional<Expression> displayed_;
    std::optional<int64_t> neutral_since_;
    std::optional<int64_t> lap_started_;
    std::optional<int64_t> missing_since_;
    bool picture_pending_ = false;
    uint64_t generation_ = 0;
    WalkupRequest worker_;
};

class WalkupRenderer {
 public:
    /** Allocate frame buffers and apply hardware brightness and current caps.
     *
     * Parameters
     * ----------
     * config : PixelConfig
     *     Pixel counts, byte order and current estimates.
     * jewel_brightness, capture_strip_brightness : float
     *     Requested fractions of full output during white illumination.
     */
    WalkupRenderer(PixelConfig config, float jewel_brightness,
                   float capture_strip_brightness = 0.20f);
    /** Access the packed frame awaiting transmission.
     *
     * Returns
     * -------
     * const Frame&
     *     Renderer-owned frame.
     */
    const Frame& frame() const { return frame_; }
    /** Access bytes from the most recently acknowledged transfer.
     *
     * Returns
     * -------
     * const std::vector<uint8_t>&
     *     Renderer-owned snapshot of the displayed frame.
     */
    const std::vector<uint8_t>& last_shown() const { return shown_; }
    /** Prepare the next frame for the LED driver.
     *
     * Parameters
     * ----------
     * target : WalkupScene
     *     Requested interaction visual.
     * capture : CaptureLighting::Phase
     *     Capture cue that can override the visual.
     * now_us : int64_t
     *     Monotonic control-task time in microseconds.
     *
     * Returns
     * -------
     * bool
     *     True if the frame should be transmitted.
     */
    bool render(WalkupScene target, CaptureLighting::Phase capture, int64_t now_us);
    /** Record the last successfully transmitted frame.
     *
     * Parameters
     * ----------
     * now_us : int64_t
     *     Reserved timestamp argument.
     */
    void shown(int64_t now_us);
    /** Adjust the green channel of the strip’s yellow scene.
     *
     * Parameters
     * ----------
     * green : uint8_t
     *     Green intensity before brightness and current limiting.
     */
    void set_yellow_green(uint8_t green) { yellow_green_ = green; }
    /** Check whether dashboard yellow calibration applies.
     *
     * Returns
     * -------
     * bool
     *     True for a steady Happy scene outside capture or a fade.
     */
    bool settled_yellow() const {
        return initialized_ && !fading_ && capture_ == CaptureLighting::Phase::Idle &&
               scene_.visual == WalkupVisual::Expression && scene_.expression == Expression::Happy;
    }

 private:
    /** Fill the target frame for the current scene or capture cue.
     *
     * Parameters
     * ----------
     * target : WalkupScene
     *     Logical scene and transition state.
     * capture : CaptureLighting::Phase
     *     Exposure cue that can override the scene.
     * now_us : int64_t
     *     Monotonic animation time in microseconds.
     */
    void draw(WalkupScene target, CaptureLighting::Phase capture, int64_t now_us);
    /** Scale target channel levels to fit the shared LED current budget.
     */
    void limit_current();
    /** Resolve an expression into its calibrated strip color.
     *
     * Parameters
     * ----------
     * emotion : Expression
     *     Accepted model class.
     *
     * Returns
     * -------
     * Scene
     *     Logical expression color with the strip yellow trim applied.
     */
    Scene strip_expression(Expression emotion) const;
    uint8_t yellow_green_ = happy_strip_green;

    PixelConfig config_;
    float jewel_brightness_;
    float capture_strip_brightness_;
    Frame frame_;
    std::vector<uint8_t> target_;
    std::vector<uint8_t> fade_from_;
    std::vector<uint8_t> shown_;
    WalkupScene scene_;
    CaptureLighting::Phase capture_ = CaptureLighting::Phase::Idle;
    bool initialized_ = false;
    bool fading_ = false;
    int64_t fade_start_ = 0;
    int64_t band_start_ = 0;
    int64_t next_frame_ = 0;
};
}  // namespace mood
