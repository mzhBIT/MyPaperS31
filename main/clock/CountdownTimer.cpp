#include "clock/CountdownTimer.h"

#include <sdkconfig.h>
#if CONFIG_IDF_TARGET_ESP32S31
#include "boards/MyPaperS31/Pins.h"
#include <M5Unified.h>
#endif

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <mutex>

namespace countdown {
namespace {

constexpr int64_t second = 1000000;
constexpr int64_t alarm_us = 30 * second;
constexpr int64_t pulse_us = 250000;
constexpr int64_t retry_us = 100000;
constexpr bool has_motor =
#if CONFIG_IDF_TARGET_ESP32S31
    true;
#else
    false;
#endif

std::mutex guard;
TaskHandle_t worker = nullptr;
State state = State::Ready;
int duration = 5 * 60;
int64_t remaining_us = int64_t(duration) * second;
int64_t deadline = 0;
int64_t alarm_end = 0;
bool motor_on = false;

#if CONFIG_IDF_TARGET_ESP32S31
bool set_motor(bool on)
{
    using namespace mypaper::board::s31;
    constexpr uint8_t motor = 1u << motor_io; // TCA9555 P0.3, active high.
    return on ? m5::In_I2C.bitOn(io_address, 2, motor, 100000)
              : m5::In_I2C.bitOff(io_address, 2, motor, 100000);
}
#endif

void notify()
{
    if (worker) xTaskNotifyGive(worker);
}

int64_t time_left(int64_t now)
{
    return state == State::Running ? std::max<int64_t>(0, deadline - now) : remaining_us;
}

void countdown_task(void *)
{
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        {
            std::lock_guard<std::mutex> lock(guard);
            const auto now = esp_timer_get_time();
            if (state == State::Running && now >= deadline) {
                state = State::Finished;
                remaining_us = 0;
                if (has_motor) alarm_end = now + alarm_us;
                ESP_LOGI("CLOCK_TIMER", "countdown finished");
            }

            int64_t next = state == State::Running ? deadline : 0;
#if CONFIG_IDF_TARGET_ESP32S31
            if (alarm_end && now >= alarm_end) alarm_end = 0;
            bool wanted = false;
            if (alarm_end) {
                const int64_t phase = (now - (alarm_end - alarm_us)) % second;
                wanted = phase < pulse_us;
                next = std::min(alarm_end, now + (wanted ? pulse_us : second) - phase);
            }
            if (motor_on != wanted) {
                if (set_motor(wanted)) motor_on = wanted;
                else next = next ? std::min(next, now + retry_us) : now + retry_us;
            }
#endif
            if (next) {
                const auto delay = std::max<int64_t>(1, next - esp_timer_get_time());
                wait = static_cast<TickType_t>((delay * configTICK_RATE_HZ + second - 1) / second);
            }
        }
        ulTaskNotifyTake(pdTRUE, wait);
    }
}

}  // namespace

Snapshot snapshot()
{
    std::lock_guard<std::mutex> lock(guard);
    return {state, int((time_left(esp_timer_get_time()) + second - 1) / second), alarm_end != 0};
}

bool toggle()
{
    std::lock_guard<std::mutex> lock(guard);
    const auto now = esp_timer_get_time();
    if (alarm_end) {
        alarm_end = 0;
    } else if (state == State::Running) {
        if (now >= deadline) return true;
        remaining_us = time_left(now);
        state = State::Paused;
    } else if (duration > 0) {
        if (!worker && xTaskCreatePinnedToCore(countdown_task, "countdown", 3072, nullptr,
                                               3, &worker, 0) != pdPASS) return false;
        if (state != State::Paused) remaining_us = int64_t(duration) * second;
        deadline = now + remaining_us;
        state = State::Running;
    }
    notify();
    return true;
}

void reset()
{
    std::lock_guard<std::mutex> lock(guard);
    state = State::Ready;
    remaining_us = int64_t(duration) * second;
    alarm_end = 0;
    notify();
}

void adjust(Field field, int steps)
{
    std::lock_guard<std::mutex> lock(guard);
    if (alarm_end || state == State::Running || state == State::Paused) return;
    const int unit = field == Field::Hours ? 3600 : field == Field::Minutes ? 60 : 1;
    const int period = field == Field::Hours ? 100 : 60;
    const int before = (duration / unit) % period;
    const int after = (before + steps % period + period) % period;
    duration += (after - before) * unit;
    state = State::Ready;
    remaining_us = int64_t(duration) * second;
}

void silence()
{
    std::lock_guard<std::mutex> lock(guard);
    alarm_end = 0;
    notify();
}

int64_t wake_deadline_us()
{
    std::lock_guard<std::mutex> lock(guard);
    if (state == State::Running) return deadline;
    return alarm_end || motor_on ? esp_timer_get_time() : 0;
}

bool alert_active()
{
    std::lock_guard<std::mutex> lock(guard);
    return alarm_end || motor_on;
}

}  // namespace countdown
