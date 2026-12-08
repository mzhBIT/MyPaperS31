#include "VibrationS31.h"
#include "Pins.h"

#include <M5Unified.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include <mutex>

namespace mypaper::board::s31::vibration {
namespace {
constexpr int64_t interval_us = 1200000;
constexpr int64_t pulse_us = 300000;
constexpr int64_t sms_pulse_us = 150000;
constexpr int64_t sms_gap_us = 150000;
constexpr int64_t sms_limit_us = 1800000;
constexpr TickType_t retry_ticks = pdMS_TO_TICKS(100);
constexpr uint8_t motor = 1u << motor_io;

std::mutex guard;
TaskHandle_t worker = nullptr;
bool countdown_on = false, call_on = false, call_pulse = false, motor_on = false;
int64_t call_requested_at = 0;
int64_t call_start = 0;
unsigned sms_edges = 0;
int64_t sms_next_edge = 0, sms_deadline = 0;
bool sms_pulse = false;

void clear_sms_locked()
{
    sms_edges = 0;
    sms_pulse = false;
}

// The countdown and the call keep their existing motor patterns.
bool apply_locked()
{
    const bool wanted = countdown_on || call_pulse || sms_pulse;
    if (motor_on == wanted) return true;
    const bool written = wanted ? m5::In_I2C.bitOn(io_address, 2, motor, 100000)
                                : m5::In_I2C.bitOff(io_address, 2, motor, 100000);
    if (written) motor_on = wanted;
    return written;
}

void run(void *)
{
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        {
            std::lock_guard<std::mutex> lock(guard);
            const auto now = esp_timer_get_time();
            if (sms_edges && (now >= sms_deadline || call_on || countdown_on)) clear_sms_locked();
            const bool sms_edge = sms_edges && now >= sms_next_edge;
            if (sms_edge) sms_pulse = !sms_pulse;
            call_pulse = false;
            if (call_on) {
                // Start the first pulse when the motor can actually be switched on.
                const int64_t phase = call_start ? (esp_timer_get_time() - call_start) % interval_us : 0;
                call_pulse = phase < pulse_us;
                const int64_t left = (call_pulse ? pulse_us : interval_us) - phase;
                wait = pdMS_TO_TICKS((left + 999) / 1000);
                wait = std::max<TickType_t>(1, wait);
            }
            if (!apply_locked()) {
                if (sms_edge) sms_pulse = !sms_pulse;
                wait = std::min(wait, retry_ticks);
            } else {
                if (sms_edge) {
                    --sms_edges;
                    sms_next_edge = esp_timer_get_time() + (sms_pulse ? sms_pulse_us : sms_gap_us);
                }
                if (call_pulse && !call_start) {
                    call_start = esp_timer_get_time();
                    ESP_LOGI("S31_VIBRATION", "incoming motor on in %ld ms",
                             long((call_start - call_requested_at) / 1000));
                }
            }
            if (sms_edges && sms_next_edge > now) {
                const auto left = std::min(sms_next_edge, sms_deadline) - esp_timer_get_time();
                wait = std::min(wait, std::max<TickType_t>(1, pdMS_TO_TICKS(std::max<int64_t>(0, left + 999) / 1000)));
            }
        }
        ulTaskNotifyTake(pdTRUE, wait);
    }
}

bool ensure_worker_locked()
{
    return worker ||
        xTaskCreatePinnedToCore(run, "s31_vibrate", 3072, nullptr, 3, &worker, 0) == pdPASS;
}
}

bool set_countdown(bool on)
{
    std::lock_guard<std::mutex> lock(guard);
    const bool previous = countdown_on;
    countdown_on = on;
    if (apply_locked()) {
        if (on) clear_sms_locked();
        if (worker) xTaskNotifyGive(worker);
        return true;
    }
    countdown_on = previous;
    return false;
}

void set_incoming_call(bool enabled)
{
    std::lock_guard<std::mutex> lock(guard);
    if (call_on == enabled) return;
    if (enabled && !ensure_worker_locked()) {
        ESP_LOGW("S31_VIBRATION", "incoming alert task unavailable");
        return;
    }
    call_on = enabled;
    if (enabled) {
        call_requested_at = esp_timer_get_time();
        call_start = 0;
    }
    xTaskNotifyGive(worker);
}

void alert_sms()
{
    std::lock_guard<std::mutex> lock(guard);
    if (call_on || countdown_on || sms_edges) return;
    if (!ensure_worker_locked()) {
        ESP_LOGW("S31_VIBRATION", "SMS alert task unavailable");
        return;
    }
    sms_next_edge = esp_timer_get_time();
    sms_deadline = sms_next_edge + sms_limit_us;
    sms_edges = 4; // On, off, on, off.
    xTaskNotifyGive(worker);
}

bool sms_alert_active()
{
    std::lock_guard<std::mutex> lock(guard);
    // Wait for the motor to be released before entering manual light sleep.
    return sms_edges || (motor_on && !countdown_on && !call_on);
}
}
