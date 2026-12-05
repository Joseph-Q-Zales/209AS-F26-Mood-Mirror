#pragma once
#include <cstdint>
#include <cstddef>
#include "esp_err.h"

namespace mood {
/** One synchronous capture outcome.
 * Attributes
 * ----------
 * ok : bool
 *     True only when classifier scores are valid.
 * no_face : bool
 *     Detection completed with no face; scores remain invalid.
 * scores : float[5]
 *     Dequantized happy, sad, angry, surprised, neutral probabilities.
 * capture_us, detect_us, preprocess_us, inference_us : int64_t
 *     Stage durations; capture includes JPEG decoding and upright rotation.
 */
struct VisionResult {
    bool ok = false;
    bool no_face = false;
    float scores[5] = {};
    int64_t capture_us = 0, detect_us = 0, preprocess_us = 0, inference_us = 0;
    int64_t diagnostic_us = 0;
};
/** Initialize camera, detector and replaceable embedded INT8 model.
 * Returns
 * -------
 * esp_err_t
 *     ESP_OK on success; initialization errors are logged with their stage.
 * Notes
 * -----
 * Call once from the vision worker. No SD or external lighting bus is used.
 */
esp_err_t vision_init();
// Optional observer receives borrowed JPEG bytes; copy before returning.
// Runs on the vision worker, before decoding; never retain the pointer.
using JpegObserver = void (*)(const uint8_t*, size_t);
/** Borrowed classifier input and crop geometry, all in rotated coordinates.
 * Notes
 * -----
 * Observer runs immediately before inference. Copy input before returning;
 * the tensor is reused. Box is detector xyxy; crop is square x, y, extent.
 */
struct ModelInputView {
    const int8_t* data;
    int size;
    float scale;
    int zero_point;
    int box[4];
    int crop[3];
    bool eye_aligned = false;
    bool contrast_normalized = false;
    float crop_quad[8] = {};  // TL, TR, BR, BL; may extend beyond the image.
};
using InputObserver = void (*)(const ModelInputView&);
// Runs on the vision worker after a usable face is selected, before preprocessing.
using FaceObserver = void (*)();
/** Acquire a QVGA camera buffer and release it after the callback.
 *
 * Parameters
 * ----------
 * observer : JpegObserver
 *     Callback borrowing camera bytes until it returns.
 *
 * Returns
 * -------
 * bool
 *     True if a valid JPEG reached the observer.
 */
bool vision_acquire_jpeg(JpegObserver observer);
/** Try to acquire a preview frame without waiting for the camera lock.
 *
 * Parameters
 * ----------
 * observer : JpegObserver
 *     Callback borrowing camera bytes until it returns.
 *
 * Returns
 * -------
 * bool
 *     True if the observer received a valid frame.
 */
bool vision_try_preview(JpegObserver observer);
/** Decode a retained camera JPEG and run the expression pipeline.
 *
 * Parameters
 * ----------
 * data : const uint8_t*
 *     Borrowed QVGA JPEG.
 * size : size_t
 *     Length of the JPEG in bytes.
 * cancelled : function pointer, optional
 *     Predicate checked between processing stages.
 * jpeg_observer : JpegObserver, optional
 *     Receives borrowed JPEG bytes.
 * input_observer : InputObserver, optional
 *     Receives the quantized tensor and crop geometry before inference.
 *
 * Returns
 * -------
 * VisionResult
 *     Scores and stage times, with separate flags for valid scores and a missed face.
 */
VisionResult vision_infer_jpeg(const uint8_t* data, size_t size,
                               bool (*cancelled)() = nullptr, JpegObserver jpeg_observer = nullptr,
                               InputObserver input_observer = nullptr);
/** Capture a fresh JPEG and run face detection and expression inference.
 *
 * Parameters
 * ----------
 * cancelled : function pointer, optional
 *     Predicate checked between processing stages.
 * jpeg_observer : JpegObserver, optional
 *     Receives borrowed JPEG bytes.
 * input_observer : InputObserver, optional
 *     Receives the quantized tensor and crop geometry before inference.
 * face_observer : FaceObserver, optional
 *     Called after face selection and before preprocessing.
 *
 * Returns
 * -------
 * VisionResult
 *     Scores and stage times, with separate flags for valid scores and a missed face.
 */
VisionResult vision_capture(bool (*cancelled)() = nullptr, JpegObserver jpeg_observer = nullptr,
                            InputObserver input_observer = nullptr, FaceObserver face_observer = nullptr);
}  // namespace mood
