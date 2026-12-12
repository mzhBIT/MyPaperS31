#pragma once
#include <esp_err.h>

namespace s31_call_audio {
esp_err_t start();
esp_err_t stop();
void request_ringtone(bool enabled);
esp_err_t play_ringtone(const char *path);
void stop_ringtone();
bool ringtone_playing();
}
