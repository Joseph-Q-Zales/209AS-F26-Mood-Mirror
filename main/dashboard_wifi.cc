#include "dashboard.h"
#include <cstring>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_wifi.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "mbedtls/platform_util.h"
#include "nvs_flash.h"

namespace dashboard {
namespace {
// The installer writes this record to the reserved last sector of the
// 4 MiB Walk-up application slot. The distributed app contains no secret.
struct NamedNetworkRecord {
    char magic[8];
    uint8_t length;
    uint8_t passphrase[63];
    uint8_t ssid[32];
    uint32_t crc;
};
static_assert(sizeof(NamedNetworkRecord) == 108);
TimerHandle_t reconnect;

/** Attempt station reconnection and rearm the timer if the attempt fails.
 */
void retry(TimerHandle_t) {
    if (esp_wifi_connect() != ESP_OK) xTimerReset(reconnect,0);
}
/** Schedule a connection attempt after station startup or disconnection.
 *
 * Parameters
 * ----------
 * id : int32_t
 *     Wi-Fi event identifier supplied by ESP-IDF.
 */
void event(void*, esp_event_base_t, int32_t id, void*) {
    if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)
        xTimerReset(reconnect,0);
}
/** Read the provisioned station settings and start the dashboard.
 *
 * Returns
 * -------
 * esp_err_t
 *     Initialization status, including invalid settings or flash layout.
 */
esp_err_t init() {
    const auto* part = esp_ota_get_running_partition();
    if (!part || part->size != 0x400000) return ESP_ERR_INVALID_SIZE;
    NamedNetworkRecord record{};
    auto err = esp_partition_read(part,part->size-4096,&record,sizeof(record));
    wifi_config_t config{};
    if (err == ESP_OK && record.length >= 8 && record.length <= sizeof(record.passphrase)) {
        if (!memcmp(record.magic,"MMWIFI02",8) &&
            record.crc == esp_rom_crc32_le(0,(const uint8_t*)&record,sizeof(record)-4)) {
            memcpy(config.sta.ssid,record.ssid,sizeof(record.ssid));
            memcpy(config.sta.password,record.passphrase,record.length);
        }
    }
    mbedtls_platform_zeroize(&record,sizeof(record));
    if (!config.sta.ssid[0]) return ESP_ERR_INVALID_STATE;
    config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_RETURN_ON_ERROR(nvs_flash_init(),"dashboard","NVS init");
    ESP_RETURN_ON_ERROR(esp_netif_init(),"dashboard","Network init");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(),"dashboard","Event loop");
    auto* station = esp_netif_create_default_wifi_sta();
    if (!station) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_ERROR(esp_netif_set_hostname(station,"walkup-mirror"),"dashboard","DHCP name");
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg),"dashboard","Wi-Fi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM),"dashboard","Wi-Fi storage");
    reconnect = xTimerCreate("wifi_retry",pdMS_TO_TICKS(2000),pdFALSE,nullptr,retry);
    if (!reconnect) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,event,nullptr),"dashboard","Wi-Fi events");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA),"dashboard","Station mode");
    err = esp_wifi_set_config(WIFI_IF_STA,&config);
    mbedtls_platform_zeroize(&config,sizeof(config));
    if (err != ESP_OK) return err;
    ESP_RETURN_ON_ERROR(start_server(),"dashboard","HTTP server");
    return esp_wifi_start();
}
}
/** Start station networking from the USB-provisioned settings sector.
 */
void start_wifi() { init(); }
}
