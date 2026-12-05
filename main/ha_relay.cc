#include "home_assistant.h"
#include <cstdio>
#include <cstring>
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_timer.h"
extern "C" {
#include "mbedtls/constant_time.h"
}
#include "freertos/FreeRTOS.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"

namespace {
struct Pairing { char magic[8]; uint8_t key[32]; };
Pairing pairing{};
// Initialized once at boot, before the HTTP task starts.
bool paired = false;
uint32_t boot_id;
portMUX_TYPE scene_lock = portMUX_INITIALIZER_UNLOCKED;
struct RoomScene { uint32_t version; char color[8]; int64_t requested_at; };
RoomScene latest{};
// Accessed only by the single HTTP worker. New boot IDs invalidate old reports.
char lamp_states[3] = "??";
char last_stamp[17]{};
int64_t received_at = -10000000;

/** Accept a fresh, signed lamp report for the current boot.
 *
 * Parameters
 * ----------
 * req : httpd_req_t*
 *     Incoming dashboard request.
 */
void receive_lamps(httpd_req_t* req) {
    char packet[29], mac[65], boot[10];
    if (httpd_req_get_hdr_value_str(req,"X-Lamp-State",packet,sizeof(packet)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req,"X-Lamp-MAC",mac,sizeof(mac)) != ESP_OK) return;
    snprintf(boot,sizeof(boot),"%08lx:",(unsigned long)boot_id);
    if (strlen(packet)!=28 || strlen(mac)!=64 || strncmp(packet,boot,9) ||
        strspn(packet+9,"0123456789abcdef")!=16 || packet[25]!=':' ||
        strspn(packet+26,"0uwiroygcbpk?")!=2 || strncmp(packet+9,last_stamp,16)<=0) return;
    char message[40];
    const auto length = snprintf(message,sizeof(message),"lamps:%s",packet);
    uint8_t digest[32];
    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),pairing.key,sizeof(pairing.key),
                        (const uint8_t*)message,length,digest)) return;
    char expected[65];
    for (size_t i=0;i<sizeof(digest);++i) snprintf(expected+2*i,3,"%02x",digest[i]);
    if (mbedtls_ct_memcmp(expected,mac,64)) return;
    memcpy(last_stamp,packet+9,16);
    memcpy(lamp_states,packet+26,3);
    received_at = esp_timer_get_time();
}

}
namespace mood {
/** Read the board’s pairing record and initialize the boot identifier.
 *
 * Returns
 * -------
 * esp_err_t
 *     ESP_OK when the partition and pairing record are usable.
 */
esp_err_t ha_init() {
    const auto* p = esp_ota_get_running_partition();
    if (!p || p->size != 0x400000) return ESP_ERR_INVALID_SIZE;
    auto err = esp_partition_read(p,p->size-8192,&pairing,sizeof(pairing));
    if (err != ESP_OK || memcmp(pairing.magic,"MMHARE01",8)) {
        mbedtls_platform_zeroize(&pairing, sizeof(pairing));
        return err != ESP_OK ? err : ESP_ERR_INVALID_STATE;
    }
    paired = true;
    boot_id = esp_random();
    return ESP_OK;
}
/** Publish a scene revision for the paired host to retrieve.
 *
 * Parameters
 * ----------
 * r, g, b : uint8_t
 *     Logical scene color before strip-specific calibration.
 * baseline : bool
 *     Request warm white regardless of the RGB channels.
 */
void ha_set_scene(uint8_t r,uint8_t g,uint8_t b,bool baseline) {
    if (!paired) return;
    char color[8]{};
    if (baseline) strcpy(color,"white");
    else snprintf(color,sizeof(color),"%02x%02x%02x",r,g,b);
    portENTER_CRITICAL(&scene_lock);
    memcpy(latest.color,color,sizeof(color));
    latest.requested_at = esp_timer_get_time();
    ++latest.version;
    portEXIT_CRITICAL(&scene_lock);
}
}

/** Format lamp feedback and the latest room target for the dashboard.
 *
 * Parameters
 * ----------
 * out : char*
 *     Destination for the JSON fields.
 * size : size_t
 *     Destination capacity in bytes.
 */
void ha_dashboard_fields(char* out,size_t size) {
    if (!paired) {
        if (size) out[0] = 0;
        return;
    }
    portENTER_CRITICAL(&scene_lock);
    const auto scene = latest;
    portEXIT_CRITICAL(&scene_lock);
    const bool fresh = esp_timer_get_time()-received_at < 8000000;
    const bool recent = scene.version && esp_timer_get_time()-scene.requested_at < 10000000;
    snprintf(out,size,",\"lamps\":\"%s\",\"roomTarget\":\"%s\",\"roomVersion\":%lu,\"roomRecent\":%d",
             fresh?lamp_states:"??",scene.color,(unsigned long)scene.version,recent);
}

/** Sign the current scene revision for the requesting host’s nonce.
 *
 * Parameters
 * ----------
 * req : httpd_req_t*
 *     Incoming dashboard request.
 *
 * Returns
 * -------
 * esp_err_t
 *     HTTP response status after sending the signed scene or an error.
 */
esp_err_t ha_scene_response(httpd_req_t* req) {
    char nonce[33];
    if (httpd_req_get_hdr_value_len(req,"X-Walkup-Nonce") != 32 ||
        httpd_req_get_hdr_value_str(req,"X-Walkup-Nonce",nonce,sizeof(nonce)) != ESP_OK ||
        strspn(nonce,"0123456789abcdef") != 32)
        return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Expected a nonce");
    portENTER_CRITICAL(&scene_lock);
    const auto scene = latest;
    portEXIT_CRITICAL(&scene_lock);
    if (!paired || !scene.version) {
        httpd_resp_set_status(req,"503 Service Unavailable");
        return httpd_resp_sendstr(req,"Unpaired");
    }
    receive_lamps(req);
    char payload[88];
    const int n = snprintf(payload,sizeof(payload),"walkup-ha:%s:%08lx:%lu:%s",nonce,
                           (unsigned long)boot_id,(unsigned long)scene.version,scene.color);
    uint8_t digest[32];
    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),pairing.key,sizeof(pairing.key),
                        (const uint8_t*)payload,n,digest) != 0)
        return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"Signing failed");
    char sig[65];
    for (size_t i=0;i<sizeof(digest);++i) snprintf(sig+2*i,3,"%02x",digest[i]);
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    httpd_resp_set_hdr(req,"X-Walkup-Signature",sig);
    return httpd_resp_send(req,payload,n);
}
