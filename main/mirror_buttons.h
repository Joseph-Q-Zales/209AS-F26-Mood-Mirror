#pragma once

#include "driver/gpio.h"
#include "iot_button.h"
#include "button_gpio.h"

namespace mood::buttons {
constexpr auto photo_switch = GPIO_NUM_42, photo_led = GPIO_NUM_41;
constexpr auto reset_switch = GPIO_NUM_40, reset_led = GPIO_NUM_39;

// Both physical switches are active-low and use the component's debounce timing.
/** Register a debounced active-low switch.
 *
 * Parameters
 * ----------
 * pin : gpio_num_t
 *     GPIO wired to the switch.
 * callback : button_cb_t
 *     Handler invoked on press-down.
 */
inline void install(gpio_num_t pin, button_cb_t callback) {
    button_config_t timing{};
    button_gpio_config_t gpio{};
    gpio.gpio_num = pin;
    gpio.active_level = 0;
    button_handle_t handle = nullptr;
    ESP_ERROR_CHECK(iot_button_new_gpio_device(&timing, &gpio, &handle));
    ESP_ERROR_CHECK(iot_button_register_cb(handle, BUTTON_PRESS_DOWN, nullptr, callback, nullptr));
}
}  // namespace mood::buttons
