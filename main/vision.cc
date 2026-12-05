#include "vision.h"
#include "../models/preprocess.h"
#include <algorithm>
#include <cmath>
#include <new>
#include <cstdio>
#include "esp_camera.h"
#include "img_converters.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "human_face_detect.hpp"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"

#if !CONFIG_SCCB_HARDWARE_I2C_PORT1
#error "Camera SCCB must use I2C1; NeoDriver owns I2C0"
#endif
#if !CONFIG_SCCB_HARDWARE_I2C_DRIVER_NEW
#error "Camera and NeoDriver require the new IDF I2C driver"
#endif

extern const unsigned char expression_model[] asm("_binary_expression_tflite_start");
namespace mood {
namespace {
constexpr char TAG[] = "vision";
constexpr int W = 320, H = 240;
constexpr size_t ARENA_BYTES = 2 * 1024 * 1024;
#if CONFIG_MOOD_EYE_ALIGNMENT
constexpr bool EYE_ALIGNMENT = true;
#else
constexpr bool EYE_ALIGNMENT = false;
#endif
#if CONFIG_MOOD_CONTRAST_NORMALIZATION
constexpr bool CONTRAST = true;
#else
constexpr bool CONTRAST = false;
#endif
uint8_t *rgb;
uint8_t *arena;
uint8_t grayscale[96 * 96];
tflite::MicroMutableOpResolver<17> ops;
tflite::MicroInterpreter *interpreter;
human_face_detect::MSRMNP *detector;
TfLiteTensor *input, *output;
bool ready;
SemaphoreHandle_t camera_lock;
int image_size;

/** Log a pipeline failure and propagate its error code.
 *
 * Parameters
 * ----------
 * stage : const char*
 *     Stage label for the diagnostic.
 * error : esp_err_t
 *     Error to report.
 *
 * Returns
 * -------
 * esp_err_t
 *     The supplied error code.
 */
esp_err_t fail(const char *stage, esp_err_t error = ESP_FAIL) {
    ESP_LOGE(TAG, "%s failed: %s", stage, esp_err_to_name(error));
    return error;
}
}  // namespace

esp_err_t vision_init() {
    if (ready) return ESP_OK;
    // Failed initialization is terminal until reboot: never double-register ops.
    static bool attempted;
    if (attempted) return ESP_ERR_INVALID_STATE;
    attempted = true;
    rgb = static_cast<uint8_t *>(heap_caps_malloc(W * H * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    arena = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, ARENA_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!rgb || !arena) return fail("PSRAM allocation", ESP_ERR_NO_MEM);
    ops.AddAdd(); ops.AddAveragePool2D(); ops.AddConv2D(); ops.AddDepthwiseConv2D();
    ops.AddMaxPool2D(); ops.AddReshape(); ops.AddSoftmax(); ops.AddMul();
    ops.AddLogistic(); ops.AddFullyConnected(); ops.AddMean(); ops.AddReduceMax();
    ops.AddConcatenation(); ops.AddQuantize();
    ops.AddShape(); ops.AddStridedSlice(); ops.AddPack();
    const auto *model = tflite::GetModel(expression_model);
    if (model->version() != TFLITE_SCHEMA_VERSION) return fail("model schema", ESP_ERR_NOT_SUPPORTED);
    interpreter = new (std::nothrow) tflite::MicroInterpreter(model, ops, arena, ARENA_BYTES);
    if (!interpreter || interpreter->AllocateTensors() != kTfLiteOk) return fail("model allocation");
    if (model->subgraphs()->Get(0)->inputs()->size() != 1 || model->subgraphs()->Get(0)->outputs()->size() != 1)
        return fail("tensor count", ESP_ERR_NOT_SUPPORTED);
    input = interpreter->input(0); output = interpreter->output(0);
    if (input->type != kTfLiteInt8 || (input->dims->size != 3 && input->dims->size != 4) || input->dims->data[0] != 1 ||
        (input->dims->size == 4 && input->dims->data[3] != 1) || input->dims->data[1] != input->dims->data[2] ||
        (input->dims->data[1] != 64 && input->dims->data[1] != 96) ||
        output->type != kTfLiteInt8 || output->bytes != 5 || output->dims->size != 2 ||
        output->dims->data[0] != 1 || output->dims->data[1] != 5 ||
        !std::isfinite(input->params.scale) || !std::isfinite(output->params.scale) ||
        !(input->params.scale > 0) || !(output->params.scale > 0) ||
        input->params.zero_point < -128 || input->params.zero_point > 127 ||
        output->params.zero_point < -128 || output->params.zero_point > 127)
        return fail("unsupported model interface", ESP_ERR_NOT_SUPPORTED);
    image_size = input->dims->data[1];
    if (input->bytes != static_cast<size_t>(image_size * image_size)) return fail("input bytes");
    detector = new (std::nothrow) human_face_detect::MSRMNP(
        "human_face_detect_msr_s8_v1.espdl", .3f, .5f,
        "human_face_detect_mnp_s8_v1.espdl", .5f, .5f);
    if (!detector) return fail("detector allocation", ESP_ERR_NO_MEM);
    camera_config_t config = {};
    config.pin_pwdn = -1; config.pin_reset = -1; config.pin_xclk = 15;
    config.pin_sccb_sda = 4; config.pin_sccb_scl = 5;
    config.pin_d0 = 11; config.pin_d1 = 9; config.pin_d2 = 8; config.pin_d3 = 10;
    config.pin_d4 = 12; config.pin_d5 = 18; config.pin_d6 = 17; config.pin_d7 = 16;
    config.pin_vsync = 6; config.pin_href = 7; config.pin_pclk = 13;
    config.xclk_freq_hz = 10000000;
    config.ledc_timer = LEDC_TIMER_0; config.ledc_channel = LEDC_CHANNEL_0;
    config.pixel_format = PIXFORMAT_JPEG; config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 12; config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_PSRAM; config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
    const auto err = esp_camera_init(&config);
    if (err != ESP_OK) return fail("camera init", err);
    camera_lock = xSemaphoreCreateMutex();
    if (!camera_lock) return fail("camera mutex", ESP_ERR_NO_MEM);
    ready = true;
    ESP_LOGI(TAG, "camera preprocessing: eye_alignment=%d contrast=%d (box fallback if eyes invalid)",
             EYE_ALIGNMENT, CONTRAST);
    ESP_LOGI(TAG, "embedded expression model size=%d arena_used=%u; identity in models/manifest.json", image_size, static_cast<unsigned>(interpreter->arena_used_bytes()));
    return ESP_OK;
}

bool vision_acquire_jpeg(JpegObserver observer) {
    if (!ready || !observer) return false;
    auto* fb = esp_camera_fb_get();
    if (!fb) return false;
    const bool valid = fb->width == W && fb->height == H && fb->format == PIXFORMAT_JPEG;
    if (valid) observer(fb->buf, fb->len);
    esp_camera_fb_return(fb);
    return valid;
}

namespace {
/** Rotate the shared RGB frame, select a face and classify its crop.
 *
 * Parameters
 * ----------
 * start : int64_t
 *     Monotonic timestamp at the start of capture or JPEG decode.
 * cancelled : function pointer
 *     Optional cancellation predicate.
 * input_observer : InputObserver
 *     Optional callback borrowing the preprocessed model input.
 * face_observer : FaceObserver
 *     Optional callback invoked after selecting a usable face.
 *
 * Returns
 * -------
 * VisionResult
 *     Stage durations, face-detection outcome and any valid class probabilities.
 */
VisionResult infer_decoded(int64_t start, bool (*cancelled)(), InputObserver input_observer,
                           FaceObserver face_observer) {
    VisionResult result;
    // OV3660/Freenove images used by the validated pipeline are upside down.
    for (int i = 0; i < W * H / 2; ++i)
        for (int c = 0; c < 3; ++c) std::swap(rgb[3 * i + c], rgb[3 * (W * H - 1 - i) + c]);
    result.capture_us = esp_timer_get_time() - start;
    if (cancelled && cancelled()) return result;
    dl::image::img_t image = {};
    image.data = rgb; image.width = W; image.height = H;
    image.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB888;
    start = esp_timer_get_time();
    auto &faces = detector->run(image);
    result.detect_us = esp_timer_get_time() - start;
    if (cancelled && cancelled()) return result;
    if (faces.empty()) { result.no_face = true; return result; }
    start = esp_timer_get_time();
    const auto best = std::max_element(faces.begin(), faces.end(), [](const auto &a, const auto &b) {
        const int area_a = (a.box[2] - a.box[0]) * (a.box[3] - a.box[1]);
        const int area_b = (b.box[2] - b.box[0]) * (b.box[3] - b.box[1]);
        if (area_a != area_b) return area_a < area_b;
        if (a.score != b.score) return a.score < b.score;
        return std::lexicographical_compare(b.box.begin(), b.box.end(), a.box.begin(), a.box.end());
    });
    const int side = std::min(H, std::max(best->box[2] - best->box[0], best->box[3] - best->box[1]));
    if (side <= 0) { fail("invalid face box"); return result; }
    if (cancelled && cancelled()) return result;
    if (face_observer) face_observer();
    if (cancelled && cancelled()) return result;
    const int x0 = std::max(0, std::min(W - side, (best->box[0] + best->box[2] - side) / 2));
    const int y0 = std::max(0, std::min(H - side, (best->box[1] + best->box[3] - side) / 2));
    FaceSampling sampling{double(x0), double(y0), double(side), 1., 0., false};
#if CONFIG_MOOD_EYE_ALIGNMENT
    if (!align_eyes(best->keypoint.data(), best->keypoint.size(), W, H, sampling))
        ESP_LOGW(TAG, "Eye landmarks unavailable/invalid; using box crop");
#endif
    preprocess_aligned_face(rgb, W, H, sampling, image_size, CONTRAST,
                            input->params.scale, input->params.zero_point, grayscale, input->data.int8);
    result.preprocess_us = esp_timer_get_time() - start;
    if (cancelled && cancelled()) return result;
    if (cancelled && cancelled()) return result;
    if (input_observer) {
        ModelInputView view{input->data.int8, image_size, input->params.scale,
            input->params.zero_point, {best->box[0], best->box[1], best->box[2], best->box[3]},
            {x0, y0, side}};
        view.eye_aligned = sampling.aligned;
        view.contrast_normalized = CONTRAST;
        for (int corner = 0; corner < 4; ++corner) {
            double x, y;
            sampling.point(corner == 1 || corner == 2 ? 1. : 0., corner >= 2 ? 1. : 0., x, y);
            view.crop_quad[2 * corner] = x; view.crop_quad[2 * corner + 1] = y;
        }
        input_observer(view);
    }
    start = esp_timer_get_time();
    const auto status = interpreter->Invoke();
    result.inference_us = esp_timer_get_time() - start;
    if (cancelled && cancelled()) return result;
    if (status != kTfLiteOk) { fail("model invoke"); return result; }
    for (int i = 0; i < 5; ++i)
        result.scores[i] = (output->data.int8[i] - output->params.zero_point) * output->params.scale;
    result.ok = true;
    return result;
}
}  // namespace

VisionResult vision_infer_jpeg(const uint8_t* data, size_t size, bool (*cancelled)(),
                               JpegObserver jpeg_observer, InputObserver input_observer) {
    if (!ready || !data || !size || (cancelled && cancelled())) return {};
    const auto start = esp_timer_get_time();
    if (jpeg_observer) jpeg_observer(data, size);
    if (!fmt2rgb888(data, size, PIXFORMAT_JPEG, rgb)) { fail("JPEG decode"); return {}; }
    return infer_decoded(start, cancelled, input_observer, nullptr);
}

bool vision_try_preview(JpegObserver observer) {
    if (xSemaphoreTake(camera_lock, 0) != pdTRUE) return false;
    const bool valid = vision_acquire_jpeg(observer);
    xSemaphoreGive(camera_lock);
    return valid;
}

/** Discard a queued frame and decode the next camera JPEG.
 *
 * Parameters
 * ----------
 * cancelled : function pointer
 *     Optional callback checked around frame acquisition.
 * jpeg_observer : JpegObserver
 *     Optional consumer of the borrowed JPEG before decode.
 *
 * Returns
 * -------
 * bool
 *     True if the shared RGB buffer contains a decoded QVGA frame.
 */
static bool capture_and_decode(bool (*cancelled)(), JpegObserver jpeg_observer) {
    auto* stale = esp_camera_fb_get();
    if (!stale) { fail("camera discard"); return false; }
    esp_camera_fb_return(stale);
    if (cancelled && cancelled()) return false;
    auto* fb = esp_camera_fb_get();
    if (!fb) { fail("camera capture"); return false; }
    if (cancelled && cancelled()) {
        esp_camera_fb_return(fb);
        return false;
    }
    if (jpeg_observer && fb->format == PIXFORMAT_JPEG) jpeg_observer(fb->buf, fb->len);
    const bool decoded = fb->width == W && fb->height == H && fb->format == PIXFORMAT_JPEG &&
                         fmt2rgb888(fb->buf, fb->len, fb->format, rgb);
    esp_camera_fb_return(fb);
    if (!decoded) fail("JPEG decode / dimensions");
    return decoded;
}

VisionResult vision_capture(bool (*cancelled)(), JpegObserver jpeg_observer, InputObserver input_observer,
                            FaceObserver face_observer) {
    if (!ready || (cancelled && cancelled())) return {};
    const auto start = esp_timer_get_time();
    xSemaphoreTake(camera_lock, portMAX_DELAY);
    const bool decoded = capture_and_decode(cancelled, jpeg_observer);
    xSemaphoreGive(camera_lock);
    if (!decoded) return {};
    return infer_decoded(start, cancelled, input_observer, face_observer);
}
}  // namespace mood
