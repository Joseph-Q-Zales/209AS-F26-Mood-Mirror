#pragma once
#include "vision.h"

namespace dashboard {
esp_err_t start_wifi();
void start_preview();
esp_err_t start_server();
bool begin_frame();
void camera(const uint8_t*, size_t);
void tensor(const mood::ModelInputView&);
void publish(const mood::VisionResult&);
void lights(bool known, unsigned r, unsigned g, unsigned b, unsigned w, bool photo, bool reset, int yellow_sample = 0, bool settled_yellow = false);
}
