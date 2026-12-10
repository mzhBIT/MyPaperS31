#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    WIFI_SETTING_SSID_MAX_LEN = 32,
    WIFI_SETTING_PASSWORD_MAX_LEN = 63,
};

typedef struct {
    char ssid[WIFI_SETTING_SSID_MAX_LEN + 1];
    int8_t rssi;
    uint8_t channel;
    bool secured;
} wifi_setting_ap_t;

typedef enum {
    WIFI_SETTING_NETWORK_WIFI = 0,
    WIFI_SETTING_NETWORK_CELLULAR = 1,
    WIFI_SETTING_NETWORK_OFF = 2,
} wifi_setting_network_mode_t;

typedef enum {
    WIFI_SETTING_POWER_ON_DEMAND = 0,
    WIFI_SETTING_POWER_ALWAYS_ON = 1,
} wifi_setting_power_mode_t;

esp_err_t wifi_setting_c6_power_on(void);
esp_err_t wifi_setting_c6_power_off(void);
// Initializes the process-wide esp-netif/default event-loop services.  USB
// Ethernet and Wi-Fi both use this entry point so either transport may start
// first without double-initializing the network stack.
esp_err_t wifi_setting_network_stack_init(void);
// Loads the persisted Wi-Fi/4G preference into internal RAM. Call once from
// the boot task before any worker with a PSRAM-backed stack can query it.
esp_err_t wifi_setting_load_network_mode(void);
// Boot-only, after board detection and before network workers: fall back to
// Wi-Fi in RAM when the saved cellular preference has no detected hardware.
void wifi_setting_apply_hardware_availability(void);
wifi_setting_power_mode_t wifi_setting_get_power_mode(void);
esp_err_t wifi_setting_set_power_mode(wifi_setting_power_mode_t mode);
// Starts the saved Wi-Fi connection in a background task when Always On is
// selected. Safe to call at boot and after a temporary AP-mode transfer.
esp_err_t wifi_setting_start_always_on(void);
// Releases an app's network use. In Always On mode the Wi-Fi connection stays.
// S31 on-demand mode stops the radio but retains driver/netif for the next app.
esp_err_t wifi_setting_release(void);
esp_err_t wifi_setting_init(void);
esp_err_t wifi_setting_scan(wifi_setting_ap_t *records,
                            size_t capacity,
                            size_t *out_count);
esp_err_t wifi_setting_connect(const char *ssid, const char *password, int timeout_ms);
esp_err_t wifi_setting_connect_saved(int timeout_ms);
bool wifi_setting_is_connected(void);
// Actual Wi-Fi radio state, independent of the selected Wi-Fi/4G uplink.
bool wifi_setting_is_enabled(void);
wifi_setting_network_mode_t wifi_setting_get_network_mode(void);
esp_err_t wifi_setting_set_network_mode(wifi_setting_network_mode_t mode);
esp_err_t wifi_setting_set_uplink_enabled(wifi_setting_network_mode_t mode, bool enabled);
bool wifi_setting_airplane_mode(void);
esp_err_t wifi_setting_set_airplane_mode(bool enabled);
bool wifi_setting_load_credentials(char *ssid,
                                   size_t ssid_size,
                                   char *password,
                                   size_t password_size);
esp_err_t wifi_setting_save_credentials(const char *ssid, const char *password);
esp_err_t wifi_setting_clear_credentials(void);
// Restore SDK Wi-Fi configuration without starting STA or connecting. Used
// during confirmed settings reset, before clearing/verifying wifi_cfg in NVS.
esp_err_t wifi_setting_reset_driver_config(void);
esp_err_t wifi_setting_deinit(bool power_down_c6);
bool wifi_setting_background_busy(void);
// File transfer owns the Wi-Fi interface until its HTTP server and radio stop.
bool wifi_setting_claim_transfer(void);
void wifi_setting_release_transfer(void);
bool wifi_setting_uplink_busy(void);
esp_err_t wifi_setting_resume_saved_async(void);

#ifdef __cplusplus
}
#endif
