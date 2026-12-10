#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// The configured file is stored in NVS. An empty path disables the ringtone.
esp_err_t phone_ringtone_set_path(const char *path);
esp_err_t phone_ringtone_get_path(char *path, unsigned size);
bool phone_incoming_vibration_enabled(void);
esp_err_t phone_set_incoming_vibration(bool enabled);
void phone_ringtone_start(void);
void phone_ringtone_stop(void);
esp_err_t sms_notification_set_path(const char *path);
esp_err_t sms_notification_get_path(char *path, unsigned size);
bool sms_vibration_enabled(void);
esp_err_t sms_set_vibration(bool enabled);
void sms_notification_start(void);
bool sms_notification_active(void);

#ifdef __cplusplus
}
#endif
