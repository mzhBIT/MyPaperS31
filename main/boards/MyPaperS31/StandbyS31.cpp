#include "StandbyS31.h"
#include "KeysS31.h"
#include "Pins.h"
#include "activities/ActivityManager.h"
#include "audio/audio_radio.h"
#include "clock/CountdownTimer.h"
#include "frontlight/frontlight.h"
#include "input/touch_input.h"
#include "time/network_time.h"
#include "ui/standby_wallpaper.h"
#include "ui/reader_book_cover.h"
#include "wifi/wifi_setting.h"
#include "ui/ControlCenter.h"
#include "boards/MyPaperS31/BluetoothRadio.h"
#include "modem/cellular_network.h"
#if CONFIG_MYPAPER_S31_CELLULAR
#include "cellular/PhoneCallS31.h"
#include "cellular/CellularWakeS31.h"
#include "cellular/SmsS31.h"
#endif
#include "lgfx/v1/platforms/esp32/Panel_EPD_2D.hpp"
#include <M5Unified.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include <algorithm>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <memory>
#include <cstdio>

namespace mypaper::board::s31::standby {
namespace {
constexpr const char* TAG = "S31_STANDBY";
// The standby preferences share the namespace cleared by Restore Defaults.
// Clearing only the wallpaper removes its path key and leaves this timeout intact.
constexpr const char* NVS_NAMESPACE = "standby_bg";
constexpr const char* NVS_AUTO_MINUTES = "auto_min";
constexpr int64_t US_PER_MINUTE = 60 * 1000000LL;
uint8_t idle_minutes = 0;
int64_t last_activity_us = 0;

bool valid_timeout(uint8_t minutes) {
    return std::find(auto_standby_options.begin(), auto_standby_options.end(), minutes) !=
           auto_standby_options.end();
}
bool pending = false;
bool shutdown_requested = false;
uint32_t requested_at = 0, generation = 0;
constexpr int held_pins[] = {sd_clk, sd_cmd, 20, 21, 22, 23, frontlight_cool, frontlight_warm};
enum class StandbyImage { None, SystemWallpaper, BookCover };

StandbyImage prepare_standby_image(const Activity &activity, bool shutting_down, int width, int height) {
    // A suspended/background reader must not affect another application's standby.
    const char *cover = shutting_down ? nullptr : activity.standby_book_cover_path();
    if (cover && cover[0] && reader_book_cover_prepare(cover, width, height, &M5.Display))
        return StandbyImage::BookCover;
    reader_book_cover_release();
    return standby_wallpaper_enabled() && standby_wallpaper_prepare(width, height)
        ? StandbyImage::SystemWallpaper : StandbyImage::None;
}

void hold_pins(bool hold) {
    for (int pin : held_pins) {
        if (hold) gpio_hold_en(static_cast<gpio_num_t>(pin));
        else gpio_hold_dis(static_cast<gpio_num_t>(pin));
    }
}
bool read_power(bool* down) {
    uint8_t ports[2];
    if (!m5::In_I2C.readRegister(io_address, 0, ports, 2, 100000)) return false;
    *down = (ports[1] & (1u << (power_key_io & 7))) == 0;
    return true;
}
bool power_pulse(bool high) {
    // Read/modify/write only P13 in output port 1; preserve touch reset,
    // Bluetooth power and every other output. Display/key I2C is idle here.
    constexpr uint8_t mask = 1u << (power_pulse_io & 7);
    return high ? m5::In_I2C.bitOn(io_address, 3, mask, 100000)
                : m5::In_I2C.bitOff(io_address, 3, mask, 100000);
}
esp_err_t cut_power() {
    constexpr uint8_t mask = 1u << (power_pulse_io & 7);
    // Set a low output latch before switching P13 to output (no spurious high).
    if (!power_pulse(false) || !m5::In_I2C.bitOff(io_address, 7, mask, 100000))
        return ESP_FAIL;
    ESP_LOGW(TAG, "hardware power-off: P13 15 pulses, high/low=100 ms");
    // IDF 6.1 Picolibc's fflush dereferences its FILE argument; fflush(NULL)
    // faults at address 0x14. Reading saves have already closed their files.
    // Flush only the two concrete console streams before pulsing the latch.
    if (stdout) std::fflush(stdout);
    if (stderr) std::fflush(stderr);
    // Normally power disappears during this sequence. Bound retries so a USB
    // powered board or broken power latch cannot get stuck forever.
    for (unsigned train = 0; train < 3; ++train) {
        for (unsigned pulse = 0; pulse < 15; ++pulse) {
            if (!power_pulse(true)) { power_pulse(false); return ESP_FAIL; }
            vTaskDelay(pdMS_TO_TICKS(100));
            if (!power_pulse(false)) { power_pulse(false); return ESP_FAIL; }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    ESP_LOGE(TAG, "power remains on after pulse trains; returning to home");
    return ESP_ERR_TIMEOUT;
}
bool local_wake_pending(bool ext1_wake = false)
{
    const auto deadline = countdown::wake_deadline_us();
    if (deadline && esp_timer_get_time() >= deadline) return true;

    // TCA INT is shared. A low level only warrants checking the power key.
    if (ext1_wake || gpio_get_level(static_cast<gpio_num_t>(io_interrupt)) == 0) {
        bool down = false;
        return read_power(&down) && down;
    }
    return false;
}

#if CONFIG_MYPAPER_S31_CELLULAR
bool consume_sms_revision(uint32_t &revision)
{
    const auto received = sms::received_revision();
    if (received == revision) return false;
    revision = received;
    return true;
}

bool wait_for_sms_alert(uint32_t &revision)
{
    for (;;) {
        if (phone::busy() || local_wake_pending()) return true;
        consume_sms_revision(revision);
        if (!sms::alert_pending()) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

bool probe_sms_in_standby(uint32_t &revision)
{
    sms::request_mailbox_check();
    cellular_wake::unpark();
    const auto deadline = esp_timer_get_time() + 4500000;
    while (sms::mailbox_check_pending() && esp_timer_get_time() < deadline) {
        if (phone::busy() || local_wake_pending()) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return wait_for_sms_alert(revision);
}

#if CONFIG_MYPAPER_S31_CELLULAR_STANDBY_ACTIVE_TEST
void wait_for_active_cellular()
{
    while (!phone::busy() && !local_wake_pending()) vTaskDelay(pdMS_TO_TICKS(20));
}
#endif

bool check_cellular_wake(uint32_t &sms_before) {
    const auto started = esp_timer_get_time();
    const auto deadline = started + 1500000;
    const auto elapsed_ms = [started] { return long((esp_timer_get_time() - started) / 1000); };
    cellular_wake::unpark(deadline);
    for (;;) {
        if (phone::busy()) {
            ESP_LOGI(TAG, "NT26 wake confirmed: call in %ld ms", elapsed_ms());
            return true;
        }
        if (consume_sms_revision(sms_before) || sms::alert_pending()) {
            ESP_LOGI(TAG, "NT26 SMS alert during standby");
            if (wait_for_sms_alert(sms_before)) return true;
            return sms::mailbox_check_pending() && probe_sms_in_standby(sms_before);
        }
        if (local_wake_pending()) return true;
        if (esp_timer_get_time() >= deadline) break;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGI(TAG, "NT26 wake window expired in %ld ms", elapsed_ms());
    return false;
}
#endif

esp_err_t sleep_until_power(bool cellular, [[maybe_unused]] uint32_t sms_before) {
    const auto irq = static_cast<gpio_num_t>(io_interrupt);
    if (!esp_sleep_is_valid_wakeup_gpio(irq)) return ESP_ERR_NOT_SUPPORTED;
    gpio_config_t config{};
    config.pin_bit_mask = 1ULL << io_interrupt;
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    esp_err_t ret = gpio_config(&config);
    if (ret != ESP_OK) return ret;
    // Never drive key pins high as outputs: leave P17 and all other TCA
    // inputs in their normal mode. Other shared-INT edges are filtered below.
    bool down = false;
    if (!read_power(&down) || down || gpio_get_level(irq) == 0) {
        ESP_LOGW(TAG, "sleep rejected: key/INT already low or TCA read failed");
        return ESP_ERR_INVALID_STATE;
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
#if CONFIG_MYPAPER_S31_CELLULAR
    auto next_sms_check = esp_timer_get_time() + sms::mailbox_check_interval_us;
#endif
    for (;;) {
#if CONFIG_MYPAPER_S31_CELLULAR
        if (cellular) {
            if (esp_timer_get_time() >= next_sms_check) {
                if (probe_sms_in_standby(sms_before)) return ESP_OK;
                next_sms_check = esp_timer_get_time() + sms::mailbox_check_interval_us;
            }
            // GPIO wake preserves the digital SRDY interrupt and pad setup.
            // Keep the existing RTC EXT1 source for the TCA power key.
            const bool parked = cellular_wake::park();
            if (phone::busy() || local_wake_pending()) return ESP_OK;
            if (consume_sms_revision(sms_before) || sms::alert_pending()) {
                if (wait_for_sms_alert(sms_before) ||
                    (sms::mailbox_check_pending() && probe_sms_in_standby(sms_before))) return ESP_OK;
                continue;
            }
            if (!parked) {
                if (!cellular_wake::requested_for_standby()) {
                    // The modem went offline. Fall back to power-key standby.
                    cellular = false;
                } else {
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
                continue;
            }
            ret = esp_sleep_enable_gpio_wakeup();
            if (ret != ESP_OK) break;
        }
#endif
        ret = esp_sleep_enable_ext1_wakeup_io(1ULL << io_interrupt, ESP_EXT1_WAKEUP_ANY_LOW);
        if (ret != ESP_OK) break;
        const auto timer_deadline = countdown::wake_deadline_us();
        auto wake_deadline = timer_deadline;
        bool sms_timer = false;
#if CONFIG_MYPAPER_S31_CELLULAR
        if (cellular && (!timer_deadline || next_sms_check < timer_deadline)) {
            wake_deadline = next_sms_check;
            sms_timer = true;
        }
#endif
        if (wake_deadline) {
            const auto left = wake_deadline - esp_timer_get_time();
            if (left <= 0) {
                if (sms_timer) {
                    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
                    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
                    continue;
                }
                ret = ESP_OK;
                break;
            }
            ret = esp_sleep_enable_timer_wakeup(left);
            if (ret != ESP_OK) break;
        }
        hold_pins(true); // Keep SD powered/mounted; retain idle bus levels.
        std::fflush(stdout);
        ret = esp_light_sleep_start();
        const auto causes = esp_sleep_get_wakeup_causes();
        hold_pins(false);
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
        if (cellular) esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
        if (wake_deadline) esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
        rtc_gpio_hold_dis(irq);
        rtc_gpio_deinit(irq);
        gpio_config(&config);
#if CONFIG_MYPAPER_S31_CELLULAR
        if (cellular && ((ret == ESP_OK && (causes & (1U << ESP_SLEEP_WAKEUP_GPIO))) ||
                         (ret == ESP_ERR_SLEEP_REJECT &&
                          gpio_get_level(static_cast<gpio_num_t>(modem_srdy)) == 0))) {
            ESP_LOGI(TAG, "NT26 SRDY wake: checking call and SMS");
            if (check_cellular_wake(sms_before)) return ESP_OK;
            // Ordinary network traffic may also assert SRDY. Leave the
            // frontlight and wallpaper in their standby state in this case.
            continue;
        }
#endif
        if (ret != ESP_OK && ret != ESP_ERR_SLEEP_REJECT) break;
        if (wake_deadline && (causes & (1U << ESP_SLEEP_WAKEUP_TIMER))) {
#if CONFIG_MYPAPER_S31_CELLULAR
            if (sms_timer) {
                next_sms_check = esp_timer_get_time();
                continue;
            }
#endif
            ESP_LOGI(TAG, "countdown timer wake");
            return ESP_OK;
        }
        if (local_wake_pending((causes & (1U << ESP_SLEEP_WAKEUP_EXT1)) != 0)) return ESP_OK;

        // Leave the displayed standby page in place while a shared interrupt
        // is still asserted. Wait before retrying the level-triggered sleep.
        const bool shared_irq_low = gpio_get_level(irq) == 0;
        if (shared_irq_low || ret == ESP_ERR_SLEEP_REJECT) vTaskDelay(pdMS_TO_TICKS(50));
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
    if (cellular) esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    return ret;
}
}

void init() {
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        uint8_t minutes = 0;
        if (nvs_get_u8(handle, NVS_AUTO_MINUTES, &minutes) == ESP_OK && valid_timeout(minutes))
            idle_minutes = minutes;
        nvs_close(handle);
    }
    note_user_activity();
}

uint8_t auto_standby_minutes() { return idle_minutes; }

esp_err_t set_auto_standby_minutes(uint8_t minutes) {
    if (!valid_timeout(minutes)) return ESP_ERR_INVALID_ARG;
    if (minutes == idle_minutes) return ESP_OK;
    nvs_handle_t handle;
    esp_err_t result = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_u8(handle, NVS_AUTO_MINUTES, minutes);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result == ESP_OK) {
        idle_minutes = minutes;
        note_user_activity();
    }
    return result;
}

void note_user_activity() { last_activity_us = esp_timer_get_time(); }

void request() {
    if (shutdown_requested) return;
    if (pending) { pending = false; ESP_LOGI(TAG, "pending standby cancelled"); return; }
    pending = true;
    generation = ActivityManager::instance().generation();
    requested_at = lgfx::millis();
    ESP_LOGI(TAG, "standby requested; waiting for display/background I/O");
}
void request_shutdown() {
    pending = shutdown_requested = true;
    generation = ActivityManager::instance().generation();
    requested_at = lgfx::millis();
    ESP_LOGW(TAG, "shutdown requested; waiting for safe I/O boundary");
}
bool service() {
    const bool automatic = !pending;
    if (countdown::alert_active()) {
        if (automatic) note_user_activity();
        else countdown::silence();
        return false;
    }
    if (automatic) {
        if (idle_minutes == 0) return false;
        if (keys::input_active() || audio_radio_get_state() == AUDIO_PLAYBACK_PLAYING) {
            note_user_activity();
            return false;
        }
        if (esp_timer_get_time() - last_activity_us < idle_minutes * US_PER_MINUTE) return false;
    }
    auto& manager = ActivityManager::instance();
    if (!automatic && (manager.generation() != generation || uint32_t(lgfx::millis()-requested_at) > 15000)) {
        pending = false;
        shutdown_requested = false;
        ESP_LOGW(TAG, "power action cancelled: activity changed or background remained busy");
        return false;
    }
#if CONFIG_MYPAPER_S31_CELLULAR
    if (phone::busy()) {
        if (automatic) note_user_activity();
        else phone::hangup();
        return false;
    }
#endif
    if (manager.is_blocked() || M5.Display.displayBusy() || touch_input_needs_fast_poll()
        || !manager.can_standby() || control_center_radio_busy()
        || wifi_setting_background_busy() || network_time_busy()) return false;
    auto* activity = manager.current();
    if (!activity) { pending = false; return false; }
    if (!network_time_try_pause()) return false;
    struct TimeResume { ~TimeResume() { network_time_resume(); } } time_resume;
    const bool shutting_down = shutdown_requested;
    pending = shutdown_requested = false;
    if (automatic) ESP_LOGI(TAG, "automatic standby after %u idle minutes", unsigned(idle_minutes));
    if (!activity->prepare_standby()) {
        ESP_LOGW(TAG, "power action cancelled: application I/O could not be stopped safely");
        return true; // Keep Wi-Fi/netif alive for the unfinished application.
    }
    activity->on_standby_enter(); // Pause reading clocks; do not count sleep.
    if (!keys::pause_for_sleep()) {
        activity->on_standby_resume();
        ESP_LOGW(TAG, "standby cancelled: key worker did not become idle");
        return true;
    }
    if (!touch_input_pause_for_sleep()) {
        keys::resume_after_sleep();
        activity->on_standby_resume();
        ESP_LOGW(TAG, "standby cancelled: touch sampler did not become idle");
        return true;
    }
    struct TouchResume {
        ~TouchResume() { touch_input_resume_after_sleep(); }
    } touch_resume;
    const bool wifi_enabled = wifi_setting_is_enabled();
    const bool wifi_connected = wifi_setting_is_connected();
    const auto bluetooth_mode = bluetooth_audio_mode();
    const bool bluetooth_enabled = bluetooth_mode != BLUETOOTH_AUDIO_LOCAL;
    const auto restore_bluetooth = [bluetooth_mode] {
        if (bluetooth_mode == BLUETOOTH_AUDIO_LOCAL || bluetooth_radio_is_enabled()) return;
        if (xTaskCreate([](void *context) {
                const auto mode = static_cast<bluetooth_audio_mode_t>(reinterpret_cast<uintptr_t>(context));
                const auto result = bluetooth_audio_set_mode(mode);
                if (result != ESP_OK) ESP_LOGW(TAG, "Bluetooth resume failed: %s", esp_err_to_name(result));
                vTaskDelete(nullptr);
            }, "bt_resume", 4096, reinterpret_cast<void *>(uintptr_t(bluetooth_mode)), 4, nullptr) != pdPASS) {
            ESP_LOGW(TAG, "Bluetooth resume task unavailable");
        }
    };
    bool keep_cellular = false;
    uint32_t sms_before = 0;
#if CONFIG_MYPAPER_S31_CELLULAR
    sms_before = sms::received_revision();
    keep_cellular = !shutting_down && cellular_wake::requested_for_standby();
#endif
    // The normal standby/shutdown path releases NT26 tasks and UHCI.
    esp_err_t ret = keep_cellular ? ESP_OK : cellular_network_suspend();
    if (ret == ESP_OK && wifi_enabled) ret = wifi_setting_deinit(false);
    if (ret == ESP_OK && bluetooth_enabled) ret = bluetooth_radio_set_enabled(false);
    using Buffer = std::unique_ptr<uint8_t, decltype(&heap_caps_free)>;
    Buffer snapshot(nullptr, heap_caps_free);
    auto* panel = static_cast<lgfx::Panel_EPD_2D*>(M5.Display.panel());
    constexpr size_t bytes = 1216u * 684u / 2;
    const auto old_mode = M5.Display.getEpdMode();
    const bool old_dither = M5.Display.getDither();
    bool wallpaper_shown = false;
    const auto image = ret == ESP_OK
        ? prepare_standby_image(*activity, shutting_down, M5.Display.width(), M5.Display.height())
        : StandbyImage::None;
    if (image != StandbyImage::None) {
        snapshot.reset(static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (snapshot && panel->copyPhysicalGrayscale4(snapshot.get(), bytes)) {
            M5.Display.startWrite();
            M5.Display.setEpdMode(lgfx::epd_mode_t::epd_quality);
            M5.Display.setDither(false);
            wallpaper_shown = image == StandbyImage::BookCover
                ? reader_book_cover_draw(M5.Display, M5.Display.width(), M5.Display.height())
                : standby_wallpaper_draw(M5.Display, M5.Display.width(), M5.Display.height());
            if (wallpaper_shown) M5.Display.display();
            M5.Display.endWrite();
            M5.Display.waitDisplay();
        } else {
            snapshot.reset();
            ESP_LOGW(TAG, "wallpaper skipped: page snapshot unavailable");
        }
    }
    reader_book_cover_release();
    standby_wallpaper_release();
    if (ret == ESP_OK && shutting_down) {
        countdown::reset();
        frontlight_set_suspended(true);
        snapshot.reset(); // No return to the old activity after closing apps.
        manager.close_apps_for_shutdown(); // Save local progress and reading time.
        M5.Display.waitDisplay();
        ret = cut_power();
        // Reaching here means the supply stayed on or an I2C/save error occurred.
        // Keep the device usable; no misleading reboot or fake shutdown.
        M5.Display.setEpdMode(old_mode);
        M5.Display.setDither(old_dither);
        frontlight_set_suspended(false);
        touch_input_cancel_until_release();
        keys::resume_after_sleep();
        cellular_network_resume();
        restore_bluetooth();
        if (manager.current()) manager.current()->on_show();
        if (wifi_connected || wifi_setting_get_power_mode() == WIFI_SETTING_POWER_ALWAYS_ON)
            wifi_setting_resume_saved_async();
        else if (wifi_enabled) wifi_setting_init();
        ESP_LOGE(TAG, "shutdown returned: %s", esp_err_to_name(ret));
        return true;
    }
    if (ret == ESP_OK) {
        frontlight_set_suspended(true); // No NVS write and no user-level change.
#if CONFIG_MYPAPER_S31_CELLULAR_STANDBY_ACTIVE_TEST
        if (keep_cellular) {
            ESP_LOGI(TAG, "enter active cellular standby test: normal modem polling, frontlight=off");
            wait_for_active_cellular();
        } else
#endif
        {
            ESP_LOGI(TAG, "enter light sleep wallpaper=%d source=%s frontlight=off nt26_wake=%d",
                wallpaper_shown, wallpaper_shown ? (image == StandbyImage::BookCover ? "book-cover" : "system") : "none",
                keep_cellular);
            ret = sleep_until_power(keep_cellular, sms_before);
        }
    }
#if CONFIG_MYPAPER_S31_CELLULAR
    if (keep_cellular) cellular_wake::unpark();
#endif
    if (snapshot) {
        M5.Display.startWrite();
        M5.Display.setEpdMode(lgfx::epd_mode_t::epd_quality);
        M5.Display.setDither(false);
        panel->writePhysicalGrayscale4(snapshot.get(), 1216, 684, M5.Display.getRotation());
        M5.Display.display();
        M5.Display.endWrite();
        M5.Display.waitDisplay();
    }
    M5.Display.setEpdMode(old_mode);
    M5.Display.setDither(old_dither);
    frontlight_set_suspended(false);
    touch_input_cancel_until_release();
    keys::resume_after_sleep(); // Swallow the wake key until its release.
    cellular_network_resume();
    restore_bluetooth();
    activity->on_standby_resume();
    if (wifi_connected || wifi_setting_get_power_mode() == WIFI_SETTING_POWER_ALWAYS_ON)
        wifi_setting_resume_saved_async();
    else if (wifi_enabled) wifi_setting_init();
    ESP_LOGI(TAG, "standby returned: %s; previous page/brightness restored", esp_err_to_name(ret));
    return true;
}
}
