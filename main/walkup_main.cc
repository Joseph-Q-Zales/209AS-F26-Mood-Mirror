#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <iterator>

#include "sdkconfig.h"
#include <optional>

#include "home_assistant.h"
#include "dashboard.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_ota_ops.h"
#include "capture_lighting.h"
#include "neodriver.h"
#include "vision.h"
#include "walkup_controller.h"
#include "mirror_buttons.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace {
constexpr bool report_each_write = true;
namespace buttons = mood::buttons;
constexpr char tag[] = "walkup";
constexpr int64_t idle_poll_us = 100000;
constexpr int64_t error_retry_us = 250000;
constexpr int64_t light_retry_us = 100000;
constexpr int64_t cue_timeout_us = 5000000;
constexpr const char* mode_names[] = {"walkup", "picture", "white"};
constexpr const char* expression_names[] = {"happy", "sad", "angry", "surprised", "neutral"};

struct Request {
    mood::WalkupRequest sample;
    int64_t started_us;
};

struct Completion {
    Request request;
    mood::VisionResult result;
    int64_t finished_us;
};

enum class VisionStatus { Starting, Ready, Unavailable };
std::atomic<VisionStatus> vision_status{VisionStatus::Starting};
std::atomic<uint64_t> active_generation{0};
// There is at most one dispatched request. Drain its signals before releasing its slot.
std::atomic<int64_t> face_at{0}, exposure_at{0};
std::atomic<int64_t> photo_at{0}, reset_at{0};
QueueHandle_t requests, completions;
TaskHandle_t control_task;
uint64_t worker_generation = 0;

/** Check the active token from the camera worker.
 *
 * Returns
 * -------
 * bool
 *     True if the control task invalidated this capture.
 */
bool canceled() { return active_generation.load() != worker_generation; }

/** Timestamp the exposure and wake the controller for a current capture.
 */
void frame_acquired(const uint8_t*, size_t) {
    if (canceled()) return;
    exposure_at.store(esp_timer_get_time());
    xTaskNotifyGive(control_task);
}

/** Notify the control task that the current request found a face.
 */
void face_detected() {
    if (canceled()) return;
    face_at.store(esp_timer_get_time());
    xTaskNotifyGive(control_task);
}

/** Timestamp a debounced Photo press and wake the control task.
 */
void photo_callback(void*, void*) {
    photo_at.store(esp_timer_get_time());
    xTaskNotifyGive(control_task);
}

/** Timestamp a debounced Reset press and wake the control task.
 */
void reset_callback(void*, void*) {
    reset_at.store(esp_timer_get_time());
    xTaskNotifyGive(control_task);
}


/** Notify the exposure sequencer and retain the dashboard image.
 *
 * Parameters
 * ----------
 * bytes : const uint8_t*
 *     Borrowed JPEG from the camera.
 * size : size_t
 *     Length of the frame in bytes.
 */
void dashboard_manual_camera(const uint8_t* bytes, size_t size) {
    frame_acquired(bytes, size);
    dashboard::camera(bytes, size);
}

/** Run camera inference for requests issued by the control task.
 *
 * Notes
 * -----
 * Completions carry the original generation so canceled results can be discarded.
 */
void vision_worker(void*) {
    const esp_err_t err = mood::vision_init();
    vision_status.store(err == ESP_OK ? VisionStatus::Ready : VisionStatus::Unavailable);
    xTaskNotifyGive(control_task);
    if (err == ESP_OK) {
        ESP_LOGI(tag, "Camera ready");
        dashboard::start_preview();
    } else {
        ESP_LOGE(tag, "Camera/model unavailable: %s", esp_err_to_name(err));
    }

    for (;;) {
        Request request{};
        if (xQueueReceive(requests, &request, portMAX_DELAY) != pdTRUE) continue;
        worker_generation = request.sample.generation;
        Completion done{};
        done.request = request;
        if (err == ESP_OK && !canceled()) {
            const bool show = dashboard::begin_frame();
            auto jpeg = request.sample.picture ? frame_acquired : nullptr;
            if (show) jpeg = request.sample.picture ? dashboard_manual_camera : dashboard::camera;
            done.result = mood::vision_capture(canceled, jpeg, show ? dashboard::tensor : nullptr,
                                               request.sample.picture ? nullptr : face_detected);
            if (show && !canceled()) dashboard::publish(done.result);
        }
        done.finished_us = esp_timer_get_time();
        xQueueSend(completions, &done, portMAX_DELAY);
        xTaskNotifyGive(control_task);
        vTaskDelay(1);
    }
}

/** Set the Photo and Reset indicator GPIO levels.
 *
 * Parameters
 * ----------
 * mode : mood::WalkupMode
 *     Current interaction mode.
 */
void set_indicators(mood::WalkupMode mode) {
    gpio_set_level(buttons::photo_led, mode == mood::WalkupMode::Picture);
    gpio_set_level(buttons::reset_led, mode == mood::WalkupMode::White);
}

/** Publish lighting derived from the last successful hardware transfer.
 *
 * Parameters
 * ----------
 * controller : const mood::WalkupController&
 *     Current interaction mode.
 * phase : mood::CaptureLighting::Phase
 *     Capture phase supplied by the control loop.
 * renderer : const mood::WalkupRenderer&
 *     Source of the transmitted frame.
 * pixels : const mood::PixelConfig&
 *     Pixel counts and channel order.
 * known : bool
 *     Whether the displayed frame is known.
 */
void report_state(const mood::WalkupController& controller, mood::CaptureLighting::Phase phase,
                  const mood::WalkupRenderer& renderer, const mood::PixelConfig& pixels,
                  bool known) {
    const auto mode = controller.mode();
    const auto& bytes = renderer.last_shown();
    unsigned r = 0, g = 0, b = 0, w = 0;
    unsigned brightest = 0;
    if (known) {
        for (size_t i = 0; i < pixels.strip_pixels * 3; i += 3) {
            const unsigned sum = bytes[i] + bytes[i + 1] + bytes[i + 2];
            if (sum <= brightest) continue;
            brightest = sum;
            const bool grb = pixels.strip_order == mood::RgbOrder::GRB;
            r = bytes[i + grb];
            g = bytes[i + !grb];
            b = bytes[i + 2];
        }
        if (pixels.jewel_pixels) w = bytes[pixels.strip_pixels * 3 + 3];
    }
    dashboard::lights(known, r, g, b, w, mode == mood::WalkupMode::Picture, mode == mood::WalkupMode::White, 0, renderer.settled_yellow());
}
// Run before the camera worker starts. Use the production renderer so both
// the current limit and transmitted levels match a steady Happy scene.
/** Restore the saved yellow trim and optionally run button-driven calibration.
 *
 * Parameters
 * ----------
 * renderer : mood::WalkupRenderer&
 *     Renderer receiving the saved or selected trim.
 * pixels : const mood::PixelConfig&
 *     Physical LED chain configuration.
 * start : bool
 *     Request interactive calibration at boot.
 * lights_ready : bool
 *     Whether LED initialization succeeded.
 */
void calibrate_yellow(mood::WalkupRenderer& renderer, const mood::PixelConfig& pixels,
                      bool start, bool lights_ready) {
    constexpr uint8_t greens[] = {255, 224, 192, mood::happy_strip_green, 128, 96, 64};
    nvs_handle_t store;
    if (nvs_open("strip_color", NVS_READWRITE, &store) != ESP_OK) return;
    uint8_t saved = mood::happy_strip_green;
    if (nvs_get_u8(store, "yellow4_trim", &saved) == ESP_OK) renderer.set_yellow_green(saved);
    // An explicit recalibration install appends a one-use ticket to the
    // 40-byte pairing record. Remember it across ordinary power cycles.
    const auto* app = esp_ota_get_running_partition();
    uint64_t ticket = 0, previous = 0;
    if (lights_ready && app && app->size == 0x400000 &&
        esp_partition_read(app, app->size - 8192 + 40, &ticket, sizeof(ticket)) == ESP_OK &&
        ticket != 0 && ticket != UINT64_MAX) {
        const auto err = nvs_get_u64(store, "yellow_ticket", &previous);
        if ((err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && previous != ticket)) &&
            nvs_set_u64(store, "yellow_ticket", ticket) == ESP_OK && nvs_commit(store) == ESP_OK)
            start = true;
    }
    if (start && lights_ready) {
        mood::ha_set_scene(255, 255, 0, false);
        gpio_set_level(buttons::photo_led, 1);
        gpio_set_level(buttons::reset_led, 1);
        size_t index = 0;
        bool show = true;
        bool released = false;
        constexpr int64_t inactivity_us = 60000000;
        auto deadline = esp_timer_get_time() + inactivity_us;
        while (esp_timer_get_time() < deadline) {
            if (show) {
                mood::WalkupRenderer sample(pixels, CONFIG_MOOD_JEWEL_BRIGHTNESS_PERCENT / 100.0f);
                sample.set_yellow_green(greens[index]);
                sample.render({mood::WalkupVisual::Expression, mood::Expression::Happy},
                              mood::CaptureLighting::Phase::Idle, esp_timer_get_time());
                const auto& f = sample.frame();
                if (f.valid && mood::neodriver_show(f.bytes.data(), f.bytes.size()) == ESP_OK) {
                    const bool grb = pixels.strip_order == mood::RgbOrder::GRB;
                    dashboard::lights(true,f.bytes[grb],f.bytes[!grb],f.bytes[2],0,true,true,index+1);
                    show = false;
                } else {
                    break;  // Resume startup with the previously saved trim.
                }
            }
            const auto photo = photo_at.exchange(0);
            const auto reset = reset_at.exchange(0);
            if (released && !show && reset) {
                if (nvs_set_u8(store,"yellow4_trim",greens[index]) == ESP_OK && nvs_commit(store) == ESP_OK) {
                    renderer.set_yellow_green(greens[index]);
                }
                break;
            } else if (released && photo) {
                deadline = esp_timer_get_time() + inactivity_us;
                index = (index + 1) % std::size(greens);
                show = true;
            }
            if (gpio_get_level(buttons::photo_switch)) released = true;
            vTaskDelay(pdMS_TO_TICKS(30));
        }
        mood::ha_set_scene(0,0,0,true);
        set_indicators(mood::WalkupMode::White);
    }
    nvs_close(store);
}
/** Log classification scores and elapsed stage times.
 *
 * Parameters
 * ----------
 * done : const Completion&
 *     Worker outcome with capture and completion timestamps.
 * scores : const mood::Scores&
 *     Class probabilities in model order.
 * stale, accepted : bool
 *     Whether the request was canceled and whether its result was accepted.
 */
void log_result(const Completion& done, const mood::Scores& scores, bool stale, bool accepted) {
    const auto top = std::max_element(scores.begin(), scores.end()) - scores.begin();
    ESP_LOGI(tag, "RESULT generation=%llu picture=%d top=%s ok=%d no_face=%d stale=%d accepted=%d "
                  "scores=[%.4f,%.4f,%.4f,%.4f,%.4f] capture_ms=%.1f detect_ms=%.1f "
                  "preprocess_ms=%.1f inference_ms=%.1f elapsed_ms=%.1f",
             static_cast<unsigned long long>(done.request.sample.generation), done.request.sample.picture,
             done.result.ok ? expression_names[top] : "unavailable", done.result.ok, done.result.no_face,
             stale, accepted, scores[0], scores[1], scores[2], scores[3], scores[4],
             done.result.capture_us / 1000., done.result.detect_us / 1000., done.result.preprocess_us / 1000.,
             done.result.inference_us / 1000., (done.finished_us - done.request.started_us) / 1000.);
}
}  // namespace

/** Initialize the mirror and run its interaction loop.
 *
 * Notes
 * -----
 * The control task owns button handling, lighting transitions and request scheduling. Camera inference runs on a separate worker.
 */
extern "C" void app_main(void) {
    ESP_LOGI(tag, "model_sha256=%s class_order=happy,sad,angry,surprised,neutral", MOOD_MODEL_SHA256);
    control_task = xTaskGetCurrentTaskHandle();
    vTaskPrioritySet(nullptr, 5);

    gpio_config_t indicators{};
    indicators.pin_bit_mask = (1ULL << buttons::photo_led) | (1ULL << buttons::reset_led);
    indicators.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&indicators));
    mood::Config policy;
    policy.confidence.min_score = CONFIG_MOOD_MIN_CONFIDENCE_PERCENT / 100.0f;
    policy.confidence.min_margin = CONFIG_MOOD_MIN_MARGIN_PERCENT / 100.0f;
    mood::WalkupController controller(policy);

    set_indicators(controller.mode());
    buttons::install(buttons::photo_switch, photo_callback);
    buttons::install(buttons::reset_switch, reset_callback);

    const bool start_yellow_test = gpio_get_level(buttons::photo_switch) == 0;
    mood::PixelConfig pixels;
    pixels.strip_pixels = CONFIG_MOOD_STRIP_PIXELS;
    pixels.max_brightness = CONFIG_MOOD_MAX_BRIGHTNESS_PERCENT / 100.0f;
    pixels.max_current_ma = CONFIG_MOOD_LED_BUDGET_MA;
#if CONFIG_MOOD_CAPTURE_STRIP
    constexpr float capture_strip = CONFIG_MOOD_CAPTURE_STRIP_BRIGHTNESS_PERCENT / 100.0f;
#else
    constexpr float capture_strip = 0.0f;
#endif
    mood::WalkupRenderer renderer(pixels, CONFIG_MOOD_JEWEL_BRIGHTNESS_PERCENT / 100.0f, capture_strip);
    const bool lights_ready = mood::neodriver_init(renderer.frame().bytes.size()) == ESP_OK;
    if (!lights_ready) ESP_LOGE(tag, "NeoDriver initialization failed");

    const auto network = mood::ha_init();
    if (network != ESP_OK) ESP_LOGW(tag, "Home Assistant unavailable: %s", esp_err_to_name(network));
    std::optional<mood::Scene> room_scene;
    const auto publish_room = [&](mood::Scene scene, bool reassert = false) {
        if (network != ESP_OK) return;
        if (!reassert && room_scene && room_scene->baseline == scene.baseline &&
            (scene.baseline || (room_scene->r == scene.r && room_scene->g == scene.g &&
                                room_scene->b == scene.b))) return;
        mood::ha_set_scene(scene.r, scene.g, scene.b, scene.baseline);
        room_scene = scene;
    };
    publish_room(mood::baseline_scene());

    const auto storage = nvs_flash_init();
    if (storage == ESP_OK) {
        const auto wifi = dashboard::start_wifi();
        if (wifi != ESP_OK) ESP_LOGW(tag, "Dashboard unavailable: %s", esp_err_to_name(wifi));
        calibrate_yellow(renderer, pixels, start_yellow_test, lights_ready);
    } else {
        ESP_LOGW(tag, "Using default calibration; NVS unavailable: %s", esp_err_to_name(storage));
    }
    requests = xQueueCreate(1, sizeof(Request));
    completions = xQueueCreate(1, sizeof(Completion));
    ESP_ERROR_CHECK(requests && completions ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(vision_worker, "walkup_vision", 16384, nullptr, 3, nullptr, 1)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    mood::CaptureLighting capture;
    Request work{};
    bool dispatched = false;
    bool light_pending = false;
    bool light_confirmed = false;
    int64_t retry_light_at = 0, next_sample_at = 0;
    int64_t presence_at = 0, expression_at = 0;
    bool band_shown = false;
    int64_t next_report = 0;
    mood::WalkupScene reported_scene{};
    auto reported_phase = capture.phase();

    for (;;) {
        const auto now = esp_timer_get_time();
        const auto photo = photo_at.exchange(0);
        const auto reset = reset_at.exchange(0);
        const auto old_mode = controller.mode();
        controller.buttons(photo != 0, reset != 0);
        if (controller.mode() != old_mode) {
            set_indicators(controller.mode());
            const auto indicated_at = esp_timer_get_time();
            active_generation.store(controller.generation());
            capture.cancel();
            // A reservation canceled before exposure has no worker completion.
            if (work.sample.generation && !dispatched) {
                controller.complete(work.sample.generation, {}, false, false, now);
                work = {};
            }
            next_sample_at = 0;
            retry_light_at = 0;
            presence_at = 0;
            expression_at = 0;
            band_shown = false;
            if (controller.mode() == mood::WalkupMode::White) {
                publish_room(mood::baseline_scene(), true);
            } else if (controller.lighting().visual == mood::WalkupVisual::Expression) {
                // Photo can settle the change band before finish_lap() runs.
                publish_room(mood::expression_scene(controller.lighting().expression));
            }
            ESP_LOGI(tag, "MODE selected=%s generation=%llu indicator_ms=%.1f",
                     mode_names[static_cast<int>(controller.mode())],
                     static_cast<unsigned long long>(controller.generation()),
                     (indicated_at - (reset ? reset : photo)) / 1000.);
        }

        // Read completion before draining the signals it was preceded by. A signal
        // arriving later is still consumed before the next request takes the slot.
        Completion done{};
        const bool completed = xQueueReceive(completions, &done, 0) == pdTRUE;
        const auto acquired = exposure_at.exchange(0);
        const auto detected = face_at.exchange(0);
        if (dispatched && work.sample.generation == controller.generation()) {
            if (acquired && capture.phase() == mood::CaptureLighting::Phase::Exposure) {
                capture.acquired();
                ESP_LOGI(tag, "EXPOSURE generation=%llu cue_to_capture_ms=%.1f",
                         static_cast<unsigned long long>(work.sample.generation),
                         (acquired - work.started_us) / 1000.);
            }
            if (detected) {
                controller.face(work.sample.generation);
                if (!presence_at) presence_at = detected;
            }
        }
        if (completed) {
            mood::Scores scores{};
            std::copy(std::begin(done.result.scores), std::end(done.result.scores), scores.begin());
            const bool stale = done.request.sample.generation != controller.generation();
            const bool was_present = controller.lighting().visual != mood::WalkupVisual::Idle;
            const bool accepted = controller.complete(done.request.sample.generation, scores, done.result.ok,
                                                       done.result.no_face, done.finished_us);
            if (!stale) {
                capture.cancel();
                if (accepted) {
                    expression_at = done.finished_us;
                    if (controller.lighting().visual == mood::WalkupVisual::Expression)
                        publish_room(mood::expression_scene(controller.lighting().expression));
                }
                if (done.result.no_face) next_sample_at = done.finished_us + idle_poll_us;
                else if (!done.result.ok) next_sample_at = done.finished_us + error_retry_us;
            }
            const bool departed = !stale && was_present && controller.lighting().visual == mood::WalkupVisual::Idle;
            if (departed) {
                publish_room(mood::baseline_scene());
                ESP_LOGI(tag, "DEPARTURE generation=%llu", static_cast<unsigned long long>(controller.generation()));
                presence_at = 0;
                expression_at = 0;
                band_shown = false;
            }
            if (done.request.sample.picture || done.result.ok || stale || departed || !done.result.no_face)
                log_result(done, scores, stale, accepted);
            work = {};
            dispatched = false;
        }

        // Begin a manual cue only after the old camera request has finished.
        const auto status = vision_status.load();
        if (!work.sample.generation && now >= next_sample_at && status != VisionStatus::Starting &&
            (status == VisionStatus::Ready || controller.mode() == mood::WalkupMode::Picture)) {
            const auto sample = controller.start();
            if (sample.generation) {
                active_generation.store(sample.generation);
                work = {sample, esp_timer_get_time()};
                if (sample.picture) {
                    if (status == VisionStatus::Ready && lights_ready) {
                        capture.begin();
                        retry_light_at = 0;
                    } else {
                        controller.complete(sample.generation, {}, false, false, now);
                        work = {};
                        ESP_LOGW(tag, "Picture unavailable: camera or lighting initialization failed");
                    }
                }
            }
        }

        // Handle pending button presses before starting a full I2C frame write.
        if (photo_at.load() || reset_at.load()) continue;
        if (controller.finish_lap(esp_timer_get_time())) {
            publish_room(mood::expression_scene(controller.lighting().expression));
        }
        const auto scene = controller.lighting();
        const auto phase = capture.phase();
        if (renderer.render(scene, phase, esp_timer_get_time())) light_pending = true;
        bool lights_written = false;
        if (lights_ready && light_pending && now >= retry_light_at) {
            const auto& frame = renderer.frame();
            const auto err = frame.valid ? mood::neodriver_show(frame.bytes.data(), frame.bytes.size())
                                         : ESP_ERR_INVALID_ARG;
            const auto sent_at = esp_timer_get_time();
            if (err == ESP_OK) {
                renderer.shown(sent_at);
                light_pending = false;
                light_confirmed = true;
                lights_written = true;
                if (phase == mood::CaptureLighting::Phase::Idle) {
                    if (scene.visual == mood::WalkupVisual::Band && !band_shown && presence_at) {
                        ESP_LOGI(tag, "BAND detection_to_light_ms=%.1f", (sent_at - presence_at) / 1000.);
                        band_shown = true;
                    }
                    if (scene.visual == mood::WalkupVisual::Expression && expression_at) {
                        ESP_LOGI(tag, "EXPRESSION class=%s result_to_light_ms=%.1f detection_to_light_ms=%.1f",
                                 expression_names[static_cast<size_t>(scene.expression)],
                                 (sent_at - expression_at) / 1000.,
                                 presence_at ? (sent_at - presence_at) / 1000. : -1.);
                        expression_at = 0;
                    }
                }
            } else {
                retry_light_at = sent_at + light_retry_us;
                ESP_LOGW(tag, "LED transfer failed: %s", esp_err_to_name(err));
            }
        }
        if ((report_each_write && lights_written) || now >= next_report || old_mode != controller.mode() || phase != reported_phase ||
            scene.visual != reported_scene.visual || scene.expression != reported_scene.expression) {
            report_state(controller, phase, renderer, pixels, light_confirmed);
            reported_scene = scene;
            reported_phase = phase;
            next_report = esp_timer_get_time() + 1000000;
        }
        // A button arriving during I2C must take effect before starting exposure.
        if (photo_at.load() || reset_at.load()) continue;
        const auto after_lights = esp_timer_get_time();
        bool dispatch = work.sample.generation && !dispatched && !work.sample.picture;
        if (capture.active() && light_confirmed && !light_pending) {
            capture.applied(after_lights);
            dispatch = dispatch || capture.tick(after_lights, int64_t(CONFIG_MOOD_CAPTURE_SETTLE_MS) * 1000);
        }
        if (dispatch) {
            ESP_ERROR_CHECK(xQueueSend(requests, &work, 0) == pdTRUE ? ESP_OK : ESP_ERR_INVALID_STATE);
            dispatched = true;
        } else if (work.sample.generation && !dispatched && work.sample.picture &&
                   after_lights - work.started_us > cue_timeout_us) {
            controller.complete(work.sample.generation, {}, false, false, after_lights);
            work = {};
            capture.cancel();
            ESP_LOGE(tag, "Picture canceled: capture lighting could not be confirmed");
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
    }
}
