#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>
#include <sdkconfig.h>

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_IDF_TARGET_ESP32S31
typedef enum {
    BLUETOOTH_AUDIO_LOCAL = 1,
    BLUETOOTH_AUDIO_TRANSMIT,
    BLUETOOTH_AUDIO_RECEIVE,
} bluetooth_audio_mode_t;

typedef struct {
    char address[13];
    char name[64];
} bluetooth_audio_device_t;

bool bluetooth_radio_available(void);
bool bluetooth_radio_is_enabled(void);
esp_err_t bluetooth_radio_set_enabled(bool enabled);
bluetooth_audio_mode_t bluetooth_audio_mode(void);
esp_err_t bluetooth_audio_set_mode(bluetooth_audio_mode_t mode);
esp_err_t bluetooth_audio_scan(void);
uint32_t bluetooth_audio_scan_revision(void);
esp_err_t bluetooth_audio_connect(const char *address);
size_t bluetooth_audio_devices(bluetooth_audio_device_t *devices, size_t capacity);
bool bluetooth_audio_connected(void);
bool bluetooth_audio_headphones_connected(void);
uint32_t bluetooth_audio_link_revision(void);
bool bluetooth_audio_get_peer_name(char *name, size_t capacity);
void bluetooth_audio_get_name(char *name, size_t capacity);
void bluetooth_audio_service(void);
#else
static inline bool bluetooth_radio_available(void) { return false; }
static inline bool bluetooth_radio_is_enabled(void) { return false; }
static inline esp_err_t bluetooth_radio_set_enabled(bool enabled) {
    return enabled ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}
#endif

#ifdef __cplusplus
}
#endif
