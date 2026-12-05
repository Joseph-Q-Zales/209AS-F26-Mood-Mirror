#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
namespace mood {
// Sampling transform from normalized output coordinates to upright RGB pixels.
struct FaceSampling {
    double mx, my, side, ex, ey;
    bool aligned;
    /** Map a normalized crop location into upright image coordinates.
     *
     * Parameters
     * ----------
     * u, v : double
     *     Normalized horizontal and vertical crop coordinates.
     * x, y : double&
     *     Output coordinates in source pixels.
     */
    void point(double u, double v, double &x, double &y) const {
        if (aligned) {
            x = mx + (u - .5) * side * ex + (v - .36) * side * -ey;
            y = my + (u - .5) * side * ey + (v - .36) * side * ex;
        } else {
            x = mx + u * side;
            y = my + v * side;
        }
    }
};

// Espressif landmark order: left eye, left mouth, nose, right eye, right mouth.
// Retain the caller's box transform when eyes are unavailable or invalid.
/** Fit the sampling transform to the two detected eyes.
 *
 * Parameters
 * ----------
 * points : const int*
 *     Five detector landmarks as alternating x and y coordinates.
 * count : int
 *     Number of coordinate values.
 * width, height : int
 *     Upright image dimensions in pixels.
 * sampling : FaceSampling&
 *     Updated only when the eye geometry passes validation.
 *
 * Returns
 * -------
 * bool
 *     True if an eye-aligned transform was installed.
 */
inline bool align_eyes(const int *points, int count, int width, int height,
                       FaceSampling &sampling) {
    if (!points || count != 10) return false;
    const int lx = points[0], ly = points[1], rx = points[6], ry = points[7];
    if (lx < 0 || rx >= width || ly < 0 || ly >= height || ry < 0 || ry >= height || rx <= lx)
        return false;
    const double dx = rx - lx, dy = ry - ly, distance = std::hypot(dx, dy);
    if (distance < 5.) return false;
    sampling = {(lx + rx) / 2., (ly + ry) / 2., distance / .40,
                dx / distance, dy / distance, true};
    return true;
}

// Caller-owned scratch avoids allocating a 96x96 image on the worker stack.
// Linear percentile interpolation matches NumPy's default percentile method.
/** Sample the detected face into the quantized classifier input.
 *
 * Parameters
 * ----------
 * rgb : const uint8_t*
 *     Upright row-major RGB888 image.
 * width, height : int
 *     Source image dimensions in pixels.
 * sampling : const FaceSampling&
 *     Transform from output coordinates to source pixels.
 * size : int
 *     Side length of the square output tensor.
 * contrast : bool
 *     Stretch intensities between grayscale percentiles 1 and 99.
 * scale : float
 *     Positive input quantization scale.
 * zero_point : int
 *     Input quantization offset.
 * gray : uint8_t*
 *     Caller-owned scratch buffer of size squared bytes.
 * dest : int8_t*
 *     Output buffer of size squared bytes.
 */
inline void preprocess_aligned_face(const uint8_t *rgb, int width, int height,
                                    const FaceSampling &sampling, int size, bool contrast,
                                    float scale, int zero_point, uint8_t *gray, int8_t *dest) {
    int histogram[256] = {};
    for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) {
        double sx, sy;
        sampling.point(double(x) / size, double(y) / size, sx, sy);
        const int ix = std::clamp(static_cast<int>(std::floor(sx)), 0, width - 1);
        const int iy = std::clamp(static_cast<int>(std::floor(sy)), 0, height - 1);
        const auto *p = rgb + 3 * (iy * width + ix);
        const auto value = (299 * p[0] + 587 * p[1] + 114 * p[2] + 500) / 1000;
        gray[y * size + x] = static_cast<uint8_t>(value);
        ++histogram[value];
    }
    const auto rank_value = [&](int rank) {
        int total = 0;
        for (int value = 0; value < 256; ++value) {
            total += histogram[value];
            if (total > rank) return value;
        }
        return 255;
    };
    const auto percentile = [&](double fraction) {
        const double rank = (size * size - 1) * fraction;
        const int lower = static_cast<int>(std::floor(rank));
        return static_cast<float>(rank_value(lower) +
            (rank_value(static_cast<int>(std::ceil(rank))) - rank_value(lower)) * (rank - lower));
    };
    const float lo = contrast ? percentile(.01) : 0.f;
    const float hi = contrast ? percentile(.99) : 255.f;
    for (int i = 0; i < size * size; ++i) {
        float value = gray[i];
        if (contrast && hi > lo) value = std::clamp((value - lo) * 255.f / (hi - lo), 0.f, 255.f);
        // Same ties-to-even rounding of the full quantized value as host replay.
        const float quantized = (value / 127.5f - 1.f) / scale + zero_point;
        dest[i] = static_cast<int8_t>(std::clamp(static_cast<int>(std::nearbyint(quantized)), -128, 127));
    }
}

/** Resize a validated square RGB crop into the model's grayscale INT8 input.
 * Parameters
 * ----------
 * rgb : const uint8_t*
 *     Upright RGB888 image buffer.
 * width : int
 *     Source image width in pixels.
 * x0, y0, side : int
 *     In-bounds square crop origin and positive side length, checked by caller.
 * size : int
 *     Output side length (64 or 96).
 * scale : float
 *     Positive input tensor quantization scale.
 * zero_point : int
 *     Input tensor quantization offset.
 * dest : int8_t*
 *     Caller-owned buffer containing at least size*size bytes.
 * Notes
 * -----
 * Uses integer grayscale, floor-index nearest resize, [-1,1] normalization,
 * and ties-away-from-zero rounding. Shared with saved-device-fixture tests.
 */
inline void preprocess_face(const uint8_t *rgb, int width, int x0, int y0,
                            int side, int size, float scale, int zero_point, int8_t *dest) {
    for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) {
        const auto *p = rgb + 3 * ((y0 + y * side / size) * width + x0 + x * side / size);
        const int gray = (299 * p[0] + 587 * p[1] + 114 * p[2] + 500) / 1000;
        const float normalized = gray / 127.5f - 1.f;
        const int q = static_cast<int>(std::round(normalized / scale)) + zero_point;
        dest[y * size + x] = static_cast<int8_t>(std::max(-128, std::min(127, q)));
    }
}
}
