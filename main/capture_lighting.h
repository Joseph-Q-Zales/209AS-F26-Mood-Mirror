#pragma once
#include <cstdint>
#include "core.h"
namespace mood {
/** Capture lighting sequencer, owned by the control task.
 * Notes
 * -----
 * Deadlines start only after successful LED transmission. A dark cue makes
 * capture visible even from steady white. White stays on through acquisition
 * (or until the demo feedback deadline for an already retained preview);
 * processing is dark. Reset/cancel clears the sequence immediately.
 */
class CaptureLighting {
 public:
    enum class Phase { Idle, DarkCue, White, Exposure, Processing };
    /** Start a dark cue before illuminating a fresh exposure.
     */
    void begin() { phase_=Phase::DarkCue; applied_=false; }
    /** Return the sequencer to idle immediately.
     */
    void cancel() { phase_=Phase::Idle; applied_=false; }
    /** Record the first successful frame application for the current phase.
     * Parameters
     * ----------
     * now : int64_t
     *     Monotonic microseconds, after I2C transmission.
     */
    void applied(int64_t now) { if(!applied_) { applied_=true; since_=now; } }
    /** Advance timed phases and return true exactly once to request a capture.
     * Parameters
     * ----------
     * now : int64_t
     *     Current monotonic time in microseconds.
     * settle_us : int64_t
     *     White exposure settling interval.
     */
    bool tick(int64_t now, int64_t settle_us) {
        if(!applied_) return false;
        if(phase_==Phase::DarkCue && now-since_>=150000) {
            phase_=Phase::White; applied_=false;
        } else if(phase_==Phase::White && now-since_>=settle_us) {
            phase_=Phase::Exposure;
            return true;
        }
        return false;
    }
    /** Advance an outstanding exposure to the processing phase.
     */
    void acquired() { if(phase_==Phase::Exposure) { phase_=Phase::Processing; applied_=false; } }
    /** Check whether the capture sequence owns lighting.
     *
     * Returns
     * -------
     * bool
     *     True in every phase except Idle.
     */
    bool active() const { return phase_!=Phase::Idle; }
    /** Read the current sequencing phase.
     *
     * Returns
     * -------
     * Phase
     *     Current capture lighting phase.
     */
    Phase phase() const { return phase_; }
    /** Select the lighting cue for the current phase.
     *
     * Parameters
     * ----------
     * strip_white : bool
     *     Illuminate the RGB strip as well as the Jewels during a white cue.
     *
     * Returns
     * -------
     * Scene
     *     Requested lighting before current limiting.
     */
    Scene scene(bool strip_white = true) const {
        if (phase_==Phase::White || phase_==Phase::Exposure)
            return strip_white ? Scene{255,255,255,255,false} : baseline_scene();
        return Scene{0,0,0,0,false};
    }
 private:
    Phase phase_=Phase::Idle;
    bool applied_=false;
    int64_t since_=0;
};
}
