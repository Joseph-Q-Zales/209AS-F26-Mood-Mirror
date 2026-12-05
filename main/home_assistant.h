#pragma once

#include <cstdint>
#include "esp_err.h"

namespace mood {
// Load the USB-provisioned key for the authenticated room-light relay.
esp_err_t ha_init();

// Publish the latest stable scene for the relay. Baseline selects warm white.
void ha_set_scene(uint8_t r, uint8_t g, uint8_t b, bool baseline);
}  // namespace mood
