#pragma once
#include <cstddef>
#include <cstdint>
#include "esp_err.h"
namespace mood {
/** Initialize the dedicated external I2C bus and seesaw byte buffer.
 * Returns
 * -------
 * esp_err_t
 *     ESP_OK on success; an I2C/configuration error otherwise.
 */
esp_err_t neodriver_init(size_t frame_bytes);
/** Transfer a complete raw RGB/RGBW frame; call only from the control task.
 * Parameters
 * ----------
 * bytes : const uint8_t*
 *     Packed strip-first frame.
 * length : size_t
 *     Must match the configured buffer size.
 * Returns
 * -------
 * esp_err_t
 *     Transfer status. No unbounded retries are performed.
 */
esp_err_t neodriver_show(const uint8_t* bytes, size_t length);
}
