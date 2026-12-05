#include "neodriver.h"
#include <algorithm>
#include <cstring>
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
namespace mood {
namespace {
i2c_master_dev_handle_t device = nullptr;
size_t configured_bytes = 0;
int64_t ready_at = 0;
constexpr uint8_t base = 0x0e;
/** Send one data block to a NeoPixel register on the seesaw.
 *
 * Parameters
 * ----------
 * reg : uint8_t
 *     Register address within the NeoPixel module.
 * data : const uint8_t*
 *     Payload bytes.
 * size : size_t
 *     Payload length in bytes.
 *
 * Returns
 * -------
 * esp_err_t
 *     I2C transfer status or an invalid-size error.
 */
esp_err_t write(uint8_t reg, const uint8_t* data, size_t size) {
    uint8_t packet[30] = {base, reg};
    if (size > sizeof(packet)-2) return ESP_ERR_INVALID_SIZE;
    if (size) memcpy(packet+2, data, size);
    return i2c_master_transmit(device, packet, size+2, 20);
}
}
esp_err_t neodriver_init(size_t frame_bytes) {
    if (!frame_bytes || frame_bytes > 1536) return ESP_ERR_INVALID_SIZE;
    i2c_master_bus_config_t bus{};
    bus.i2c_port = I2C_NUM_0;
    bus.sda_io_num = GPIO_NUM_21;
    bus.scl_io_num = GPIO_NUM_47;
    bus.clk_source = I2C_CLK_SRC_DEFAULT;
    bus.glitch_ignore_cnt = 7;
    bus.flags.enable_internal_pullup = true;
    i2c_master_bus_handle_t handle;
    esp_err_t err = i2c_new_master_bus(&bus, &handle);
    if (err != ESP_OK) return err;
    i2c_device_config_t cfg{};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = 0x60;
    cfg.scl_speed_hz = 100000;
    err = i2c_master_bus_add_device(handle, &cfg, &device);
    if (err != ESP_OK) return err;
    const uint8_t pin = 15, speed = 1;
    const uint8_t len[] = {uint8_t(frame_bytes >> 8), uint8_t(frame_bytes)};
    if ((err=write(1,&pin,1)) != ESP_OK) return err;
    if ((err=write(2,&speed,1)) != ESP_OK) return err;
    if ((err=write(3,len,2)) != ESP_OK) return err;
    configured_bytes = frame_bytes;
    return ESP_OK;
}
esp_err_t neodriver_show(const uint8_t* bytes, size_t length) {
    if (!device || length != configured_bytes || !bytes) return ESP_ERR_INVALID_ARG;
    const int64_t remaining = ready_at-esp_timer_get_time();
    if (remaining > 0) vTaskDelay(pdMS_TO_TICKS((remaining+999)/1000));
    for (size_t offset=0; offset<length; offset+=24) {
        const size_t n = std::min(size_t(24),length-offset);
        uint8_t chunk[26] = {uint8_t(offset>>8),uint8_t(offset)};
        memcpy(chunk+2,bytes+offset,n);
        esp_err_t err = write(4,chunk,n+2);
        if (err != ESP_OK) return err;
    }
    esp_err_t err=write(5,nullptr,0);
    // 800kHz raw transmission plus latch and margin; I2C unavailable during show.
    ready_at=esp_timer_get_time()+int64_t(length)*10+500;
    return err;
}
}
