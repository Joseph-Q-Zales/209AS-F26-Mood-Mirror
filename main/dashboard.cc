#include "dashboard.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

void ha_dashboard_fields(char*,size_t);
esp_err_t ha_scene_response(httpd_req_t* req);

extern const char dashboard_html[] asm("_binary_dashboard_html_start");
namespace dashboard {
namespace {
// Single vision producer, single HTTP worker. A socket can retain one slot
// while the camera continues swapping the two remaining slots.
struct Frame {
    uint8_t jpeg[64 * 1024];
    int8_t input[64 * 64];
    size_t length;
    mood::ModelInputView geometry;
    mood::VisionResult result;
    uint32_t id;
};
Frame* frames;
int writing = 0, latest = -1, reading = -1;
uint32_t sequence = 0;
struct LightState { bool known; unsigned r,g,b,w; bool photo,reset; int yellow_sample; bool settled_yellow; };
LightState light{};
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
std::atomic<int64_t> last_poll{-10000000};

// One compressed preview slot. A slow HTTP reader can drop a preview, but
// never retains the camera framebuffer or locks the analyzed-frame slots.
constexpr size_t preview_capacity = 64 * 1024;
uint8_t* preview_bytes;
size_t preview_length;
std::atomic<uint32_t> preview_sequence{0};
SemaphoreHandle_t preview_lock;

/** Copy a preview JPEG while holding the preview buffer lock.
 *
 * Parameters
 * ----------
 * bytes : const uint8_t*
 *     Camera-owned JPEG bytes.
 * length : size_t
 *     Number of bytes in the frame.
 */
void copy_preview(const uint8_t* bytes, size_t length) {
    if (length > preview_capacity || xSemaphoreTake(preview_lock, 0) != pdTRUE) return;
    memcpy(preview_bytes, bytes, length);
    preview_length = length;
    ++preview_sequence;
    xSemaphoreGive(preview_lock);
}

/** Refresh preview images while a dashboard client is polling.
 */
void preview_worker(void*) {
    for (;;) {
        if (esp_timer_get_time() - last_poll.load() < 5000000) mood::vision_try_preview(copy_preview);
        vTaskDelay(pdMS_TO_TICKS(180));
    }
}

/** Serve the most recent preview JPEG when one is available.
 *
 * Parameters
 * ----------
 * req : httpd_req_t*
 *     Incoming dashboard request.
 *
 * Returns
 * -------
 * esp_err_t
 *     HTTP response status from the ESP-IDF server.
 */
esp_err_t preview_image(httpd_req_t* req) {
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!preview_sequence.load() || xSemaphoreTake(preview_lock, 0) != pdTRUE) {
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, nullptr, 0);
    }
    char id[16];
    snprintf(id, sizeof(id), "%lu", (unsigned long)preview_sequence.load());
    httpd_resp_set_hdr(req, "X-Preview-Id", id);
    httpd_resp_set_type(req, "image/jpeg");
    const auto err = httpd_resp_send(req, (const char*)preview_bytes, preview_length);
    xSemaphoreGive(preview_lock);
    return err;
}
/** Serve the embedded dashboard and its model identity header.
 *
 * Parameters
 * ----------
 * req : httpd_req_t*
 *     Incoming dashboard request.
 *
 * Returns
 * -------
 * esp_err_t
 *     HTTP response status from the ESP-IDF server.
 */
esp_err_t page(httpd_req_t* req) {
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    httpd_resp_set_hdr(req,"X-Model-SHA256",MOOD_MODEL_SHA256);
    return httpd_resp_sendstr(req,dashboard_html);
}
/** Return the current frame IDs, light levels and room-lamp state.
 *
 * Parameters
 * ----------
 * req : httpd_req_t*
 *     Incoming dashboard request.
 *
 * Returns
 * -------
 * esp_err_t
 *     HTTP response status from the ESP-IDF server.
 */
esp_err_t state(httpd_req_t* req) {
    last_poll.store(esp_timer_get_time());
    portENTER_CRITICAL(&lock);
    const auto l = light;
    const auto id = sequence;
    portEXIT_CRITICAL(&lock);
    char room[112]{};
    ha_dashboard_fields(room,sizeof(room));
    char json[320];
    snprintf(json,sizeof(json),"{\"id\":%lu,\"previewId\":%lu,\"known\":%d,\"rgb\":[%u,%u,%u],\"white\":%u,\"photo\":%d,\"reset\":%d,\"yellowSample\":%d,\"settledYellow\":%d%s}",
             (unsigned long)id,(unsigned long)preview_sequence.load(),l.known,l.r,l.g,l.b,l.w,l.photo,l.reset,l.yellow_sample,l.settled_yellow,room);
    httpd_resp_set_type(req,"application/json");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    return httpd_resp_sendstr(req,json);
}
/** Stream a metadata line followed by the retained JPEG and INT8 crop.
 *
 * Parameters
 * ----------
 * req : httpd_req_t*
 *     Incoming dashboard request.
 *
 * Returns
 * -------
 * esp_err_t
 *     HTTP response status from the ESP-IDF server.
 */
esp_err_t frame(httpd_req_t* req) {
    portENTER_CRITICAL(&lock);
    const int slot = reading = latest;
    portEXIT_CRITICAL(&lock);
    if (slot < 0) return httpd_resp_send_err(req,HTTPD_404_NOT_FOUND,"Waiting for camera");
    const Frame& f = frames[slot];
    const auto& g = f.geometry;
    const auto& q = g.crop_quad;
    const auto& s = f.result.scores;
    char json[512];
    snprintf(json,sizeof(json),"{\"id\":%lu,\"jpeg\":%u,\"size\":%d,\"scale\":%.9g,\"zero\":%d,"
             "\"quad\":[%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f],\"ok\":%d,"
             "\"noFace\":%d,\"scores\":[%.6f,%.6f,%.6f,%.6f,%.6f]}\n",
             (unsigned long)f.id,(unsigned)f.length,g.size,g.scale,g.zero_point,
             q[0],q[1],q[2],q[3],q[4],q[5],q[6],q[7],f.result.ok,f.result.no_face,
             s[0],s[1],s[2],s[3],s[4]);
    httpd_resp_set_type(req,"application/octet-stream");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    auto err = httpd_resp_sendstr_chunk(req,json);
    if (err == ESP_OK && f.length) err = httpd_resp_send_chunk(req,(const char*)f.jpeg,f.length);
    if (err == ESP_OK && g.size) err = httpd_resp_send_chunk(req,(const char*)f.input,g.size*g.size);
    portENTER_CRITICAL(&lock);
    reading = -1;
    portEXIT_CRITICAL(&lock);
    return err == ESP_OK ? httpd_resp_send_chunk(req,nullptr,0) : err;
}
}
/** Clear the vision worker’s slot for a new analysis.
 *
 * Returns
 * -------
 * bool
 *     True when storage is available for camera and tensor callbacks.
 */
bool begin_frame() {
    if (!frames) return false;
    auto& f = frames[writing];
    f.length = 0;
    f.geometry = {};
    return true;
}
/** Copy a camera JPEG into the current analysis slot.
 *
 * Parameters
 * ----------
 * data : const uint8_t*
 *     Borrowed camera bytes.
 * size : size_t
 *     JPEG byte length. Oversize images are skipped.
 */
void camera(const uint8_t* data,size_t size) {
    auto& f = frames[writing];
    if (size <= sizeof(f.jpeg)) { memcpy(f.jpeg,data,size); f.length = size; }
}
/** Save the classifier input alongside its source image.
 *
 * Parameters
 * ----------
 * input : const mood::ModelInputView&
 *     Borrowed tensor and crop geometry for the current analysis.
 */
void tensor(const mood::ModelInputView& input) {
    auto& f = frames[writing];
    if (input.size != 64) return;
    f.geometry = input;
    f.geometry.data = nullptr;
    memcpy(f.input,input.data,sizeof(f.input));
}
/** Expose the completed frame to the HTTP worker.
 *
 * Parameters
 * ----------
 * result : const mood::VisionResult&
 *     Classification outcome associated with the current write slot.
 */
void publish(const mood::VisionResult& result) {
    auto& f = frames[writing];
    f.result = result;
    portENTER_CRITICAL(&lock);
    f.id = ++sequence;
    latest = writing;
    for (int i=0;i<3;++i) {
        if (i != latest && i != reading) { writing = i; break; }
    }
    portEXIT_CRITICAL(&lock);
}
/** Publish the most recent physical lighting state.
 *
 * Parameters
 * ----------
 * known : bool
 *     Whether a transmitted frame is available.
 * r, g, b, w : unsigned
 *     Strip RGB channels and Jewel white channel.
 * photo, reset : bool
 *     Button indicator states.
 * yellow_sample : int
 *     One-based calibration sample, or zero outside calibration.
 * settled_yellow : bool
 *     Whether the strip has settled on its calibrated Happy color.
 */
void lights(bool known,unsigned r,unsigned g,unsigned b,unsigned w,bool photo,bool reset,int yellow_sample,bool settled_yellow) {
    portENTER_CRITICAL(&lock);
    light = {known,r,g,b,w,photo,reset,yellow_sample,settled_yellow};
    portEXIT_CRITICAL(&lock);
}
/** Start the low-priority preview task once its storage is available.
 */
void start_preview() {
    if (!frames || !preview_bytes || !preview_lock) return;
    xTaskCreatePinnedToCore(preview_worker, "wifi_preview", 4096, nullptr, 1, nullptr, 0);
}
/** Allocate dashboard buffers and register the HTTP routes.
 *
 * Returns
 * -------
 * esp_err_t
 *     ESP_OK on success or an allocation, startup or route registration error.
 */
esp_err_t start_server() {
    frames = static_cast<Frame*>(heap_caps_calloc(3,sizeof(Frame),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if (!frames) return ESP_ERR_NO_MEM;
    preview_lock = xSemaphoreCreateMutex();
    preview_bytes = static_cast<uint8_t*>(heap_caps_malloc(preview_capacity,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if (!preview_lock || !preview_bytes) return ESP_ERR_NO_MEM;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.core_id = 0;
    config.task_priority = 2;
    config.send_wait_timeout = 2;
    config.lru_purge_enable = true;
    httpd_handle_t server;
    auto err = httpd_start(&server,&config);
    if (err != ESP_OK) return err;
    for (auto route : {httpd_uri_t{"/",HTTP_GET,page,nullptr},httpd_uri_t{"/state",HTTP_GET,state,nullptr},
                      httpd_uri_t{"/ha-scene",HTTP_GET,ha_scene_response,nullptr},
                      httpd_uri_t{"/preview",HTTP_GET,preview_image,nullptr},
                      httpd_uri_t{"/frame",HTTP_GET,frame,nullptr}}) {
        err = httpd_register_uri_handler(server,&route);
        if (err != ESP_OK) { httpd_stop(server); return err; }
    }
    return ESP_OK;
}
}
