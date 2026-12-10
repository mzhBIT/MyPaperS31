#include "audio/phone_ringtone.h"

#include "audio/audio_file_formats.h"
#include "audio/audio_radio.h"
#include <sdkconfig.h>
#if CONFIG_IDF_TARGET_ESP32S31
#include "audio/S31CallAudio.h"
#endif

#include <atomic>
#include <cstdio>
#include <esp_timer.h>
#include <cstring>
#include <sys/stat.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"

namespace {

constexpr char TAG[] = "PHONE_RING";
constexpr char NVS_NAMESPACE[] = "phone";
constexpr char VIBRATION_KEY[] = "vibrate";
constexpr char SMS_VIBRATION_KEY[] = "sms_vibrate";
constexpr size_t PATH_SIZE = 384;

struct Tone {
    const char *path_key;
    const char *enable_key;
    std::atomic<bool> muted{false};
};
Tone s_phone_tone{"ringtone", "ring_enabled"};
Tone s_sms_tone{"sms_tone", "sms_enabled"};

enum class CommandType : uint8_t { Start, Stop, SmsTone };
struct Command {
    CommandType type;
    char path[PATH_SIZE];
};

QueueHandle_t s_commands = nullptr;
std::atomic<bool> s_sms_tone_active{false};

bool playable_file(const char *path)
{
    if (!path || std::strncmp(path, "/sdcard/", 8) != 0 ||
        !audio_file_formats::is_supported(path)) return false;
    struct stat st{};
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

esp_err_t play(const char *path)
{
#if CONFIG_IDF_TARGET_ESP32S31
    return s31_call_audio::play_ringtone(path);
#else
    audio_radio_force_speaker(true);
    return audio_radio_play_file(path);
#endif
}

void stop_playback()
{
#if CONFIG_IDF_TARGET_ESP32S31
    s31_call_audio::stop_ringtone();
#else
    audio_radio_stop();
    audio_radio_deinit();
    audio_radio_force_speaker(false);
#endif
}

void worker(void *)
{
    bool active = false;
    bool repeat = false;
    int64_t sms_deadline = 0;
    char current[PATH_SIZE]{};
    for (;;) {
        Command command{};
        if (xQueueReceive(s_commands, &command, active ? pdMS_TO_TICKS(100) : portMAX_DELAY) == pdTRUE) {
            const bool sms = command.type == CommandType::SmsTone;
            if (sms && ((active && repeat) || audio_radio_get_state() == AUDIO_PLAYBACK_PLAYING ||
                        audio_radio_get_state() == AUDIO_PLAYBACK_PAUSED)) {
                s_sms_tone_active.store(false);
                continue;
            }
            if (command.type == CommandType::Stop) {
                if (active) stop_playback();
                active = false;
                current[0] = '\0';
                s_sms_tone_active.store(false);
            } else if (!(sms ? s_sms_tone : s_phone_tone).muted.load() && playable_file(command.path)) {
                if (active && repeat && !sms && std::strcmp(current, command.path) == 0) continue;
                if (active) stop_playback();
#if !CONFIG_IDF_TARGET_ESP32S31
                else if (audio_radio_get_state() == AUDIO_PLAYBACK_PLAYING ||
                         audio_radio_get_state() == AUDIO_PLAYBACK_PAUSED) {
                    audio_radio_stop();
                }
#endif
                std::snprintf(current, sizeof(current), "%s", command.path);
                repeat = !sms;
#if CONFIG_IDF_TARGET_ESP32S31
                if (sms) s31_call_audio::request_ringtone(true);
#endif
                const esp_err_t ret = play(current);
                active = ret == ESP_OK;
                if (sms) sms_deadline = esp_timer_get_time() + 2000000;
                if (!active) {
                    ESP_LOGW(TAG, "Alert playback stopped: %s", esp_err_to_name(ret));
                    stop_playback();
                }
                if (!active || repeat) s_sms_tone_active.store(false);
            } else if (sms) {
                s_sms_tone_active.store(false);
            } else if (active && !repeat) {
                stop_playback();
                active = false;
                s_sms_tone_active.store(false);
            }
        }
        if (active && (repeat ? s_phone_tone : s_sms_tone).muted.load()) {
            stop_playback();
            active = false;
            s_sms_tone_active.store(false);
        }
        if (active) {
            const auto state = audio_radio_get_state();
            if (!repeat && (state == AUDIO_PLAYBACK_FINISHED || state == AUDIO_PLAYBACK_STOPPED ||
                            state == AUDIO_PLAYBACK_ERROR || esp_timer_get_time() >= sms_deadline)) {
                stop_playback();
                active = false;
                s_sms_tone_active.store(false);
            } else if (repeat && (state == AUDIO_PLAYBACK_FINISHED || state == AUDIO_PLAYBACK_STOPPED)) {
                const auto ret = play(current);
                if (ret != ESP_OK) {
                    ESP_LOGW(TAG, "Ringtone repeat stopped: %s", esp_err_to_name(ret));
                    stop_playback();
                    active = false;
                }
            } else if (state == AUDIO_PLAYBACK_ERROR) {
                ESP_LOGW(TAG, "Ringtone decoder stopped with an error");
                stop_playback();
                active = false;
            }
        }
    }
}

bool ensure_worker()
{
    if (s_commands) return true;
    s_commands = xQueueCreate(1, sizeof(Command));
    if (!s_commands) return false;
    // audio_radio_play_file() reads NVS and may disable the SPI flash/PSRAM
    // cache. A task executing that path must have an internal-RAM stack.
    if (xTaskCreatePinnedToCore(worker, "phone_ring", 8192, nullptr, 4,
                                nullptr, 0) == pdPASS) return true;
    vQueueDelete(s_commands);
    s_commands = nullptr;
    return false;
}

esp_err_t set_path(Tone &tone, const char *path)
{
    if (!path || std::strlen(path) >= PATH_SIZE ||
        (path[0] && !playable_file(path))) return ESP_ERR_INVALID_ARG;
    nvs_handle_t handle = 0;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (ret != ESP_OK) return ret;
    ret = path[0] ? nvs_set_str(handle, tone.path_key, path) : nvs_erase_key(handle, tone.path_key);
    if (ret == ESP_ERR_NVS_NOT_FOUND && !path[0]) ret = ESP_OK;
    if (ret == ESP_OK) ret = nvs_set_u8(handle, tone.enable_key, path[0] ? 1 : 0);
    if (ret == ESP_OK) ret = nvs_commit(handle);
    nvs_close(handle);
    if (ret == ESP_OK) tone.muted.store(!path[0]);
    return ret;
}

esp_err_t get_path(const Tone &tone, char *path, unsigned size, bool require_enabled = false)
{
    if (!path || size == 0) return ESP_ERR_INVALID_ARG;
    path[0] = '\0';
    nvs_handle_t handle = 0;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (ret != ESP_OK) return ret;
    if (require_enabled) {
        uint8_t enabled = 0;
        ret = nvs_get_u8(handle, tone.enable_key, &enabled);
        // A legacy saved path was audible before the separate switch existed.
        if (ret != ESP_ERR_NVS_NOT_FOUND && (ret != ESP_OK || !enabled)) {
            nvs_close(handle);
            return ret;
        }
    }
    size_t length = size;
    ret = nvs_get_str(handle, tone.path_key, path, &length);
    nvs_close(handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (ret != ESP_OK) path[0] = '\0';
    return ret;
}

bool vibration_enabled(const char *key)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return true;
    uint8_t enabled = 1;
    const auto result = nvs_get_u8(handle, key, &enabled);
    nvs_close(handle);
    return result != ESP_OK || enabled != 0;
}

esp_err_t set_switch(const char *key, bool enabled)
{
    nvs_handle_t handle;
    auto result = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_u8(handle, key, enabled ? 1 : 0);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result;
}

bool tone_enabled(const Tone &tone)
{
    char path[PATH_SIZE];
    return get_path(tone, path, sizeof(path), true) == ESP_OK && path[0];
}

esp_err_t set_tone_enabled(Tone &tone, bool enabled)
{
    if (enabled) {
        char path[PATH_SIZE];
        const auto result = get_path(tone, path, sizeof(path));
        if (result != ESP_OK) return result;
        if (!playable_file(path)) return ESP_ERR_NOT_FOUND;
    }
    const auto result = set_switch(tone.enable_key, enabled);
    if (result == ESP_OK) tone.muted.store(!enabled);
    return result;
}

} // namespace

extern "C" esp_err_t phone_ringtone_set_path(const char *path) { return set_path(s_phone_tone, path); }
extern "C" esp_err_t phone_ringtone_get_path(char *path, unsigned size) { return get_path(s_phone_tone, path, size); }
extern "C" bool phone_ringtone_enabled(void) { return tone_enabled(s_phone_tone); }
extern "C" esp_err_t phone_ringtone_set_enabled(bool enabled) { return set_tone_enabled(s_phone_tone, enabled); }
extern "C" esp_err_t sms_notification_set_path(const char *path) { return set_path(s_sms_tone, path); }
extern "C" esp_err_t sms_notification_get_path(char *path, unsigned size) { return get_path(s_sms_tone, path, size); }
extern "C" bool sms_notification_enabled(void) { return tone_enabled(s_sms_tone); }
extern "C" esp_err_t sms_notification_set_enabled(bool enabled) { return set_tone_enabled(s_sms_tone, enabled); }

extern "C" bool phone_incoming_vibration_enabled(void) { return vibration_enabled(VIBRATION_KEY); }
extern "C" esp_err_t phone_set_incoming_vibration(bool enabled) { return set_switch(VIBRATION_KEY, enabled); }
extern "C" bool sms_vibration_enabled(void) { return vibration_enabled(SMS_VIBRATION_KEY); }
extern "C" esp_err_t sms_set_vibration(bool enabled) { return set_switch(SMS_VIBRATION_KEY, enabled); }

extern "C" void phone_ringtone_start(void)
{
    Command command{};
    if (get_path(s_phone_tone, command.path, sizeof(command.path), true) != ESP_OK || !command.path[0]) {
        if (s_sms_tone_active.load()) phone_ringtone_stop();
        return;
    }
    if (!ensure_worker()) {
        ESP_LOGW(TAG, "Ringtone worker unavailable");
        return;
    }
    command.type = CommandType::Start;
#if CONFIG_IDF_TARGET_ESP32S31
    s31_call_audio::request_ringtone(true);
#endif
    xQueueOverwrite(s_commands, &command);
}

extern "C" void phone_ringtone_stop(void)
{
#if CONFIG_IDF_TARGET_ESP32S31
    s31_call_audio::request_ringtone(false);
#endif
    if (!s_commands) return;
    Command command{};
    command.type = CommandType::Stop;
    xQueueOverwrite(s_commands, &command);
}

extern "C" void sms_notification_start(void)
{
    if (s_sms_tone_active.load()) return;
    Command command{};
    if (get_path(s_sms_tone, command.path, sizeof(command.path), true) != ESP_OK ||
        !command.path[0] || !ensure_worker()) return;
    command.type = CommandType::SmsTone;
    s_sms_tone_active.store(true);
    if (xQueueSend(s_commands, &command, 0) != pdTRUE) s_sms_tone_active.store(false);
}

extern "C" bool sms_notification_active(void) { return s_sms_tone_active.load(); }
