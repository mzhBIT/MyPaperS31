#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_system.h>
#if CONFIG_IDF_TARGET_ESP32P4
#include <esp_hosted.h>
#endif
#include <driver/gpio.h>
#include <nvs_flash.h>
#include <M5Unified.h>
#include <algorithm>

#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/PhoneActivity.h"
#include "modem/ml307_voice.h"
#include "input/touch_input.h"
#include "storage/app_paths.h"
#include "storage/storage_sdcard.h"
#include "usb/usb_msc_mode.h"
#include "usb/usb_modem_probe.h"
#include "usb/usb_transfer_boot.h"
#include "reader_font.h"
#include "reader_style.h"
#include "ui/UiLocale.h"
#include "ui/ControlCenter.h"
#include "wifi/wifi_setting.h"
#include "boards/Board.h"
#if CONFIG_IDF_TARGET_ESP32S31
#include "boards/MyPaperS31/KeysS31.h"
#include "boards/MyPaperS31/BluetoothRadio.h"
#include "boards/MyPaperS31/StandbyS31.h"
#if CONFIG_MYPAPER_S31_CELLULAR
#include "boards/MyPaperS31/cellular/NotificationsS31.h"
#endif
#endif

extern void launch_home();

static const char *TAG = "MyPaper";

// Temporary EPD electrical/timing diagnostic.  Keep exactly one display()
// request so repeated application refreshes cannot accumulate on the panel.
#define MYPAPER_P4_EPD_SINGLE_REFRESH_TEST 0
#define MYPAPER_P4_EPD_DATA_AAAA_HOLD_TEST 0

static void init_nvs()
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
}

extern "C" void app_main(void)
{
#if CONFIG_MYPAPER_S31_EPD_FRAME_TIMINGS
    esp_log_level_set("Panel_EPD_2D", ESP_LOG_INFO);
#else
    esp_log_level_set("Panel_EPD_2D", ESP_LOG_NONE);
#endif
#if CONFIG_IDF_TARGET_ESP32S31
    static_assert(CONFIG_ESP_MAIN_TASK_STACK_SIZE >= 32768,
                  "S31 shared reader requires >= 32 KiB main stack for FreeType");
    ESP_LOGI(TAG, "S31 full application: shared P4 home/activities/refresh policies");
#endif
    init_nvs();
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
    mypaper::board::s31::notifications::init();
#endif
    control_center_load_preferences();
    mypaper::board::log_profile();

    esp_err_t locale_ret = ui_locale::init();
    if (locale_ret != ESP_OK) {
        ESP_LOGW(TAG, "UI language preload failed; using English: %s",
                 esp_err_to_name(locale_ret));
    }

    // Cache the persisted network choice while the boot task still uses an
    // internal-RAM stack. Runtime network workers can live in PSRAM, but they
    // must not access NVS because flash operations disable the PSRAM cache.
    esp_err_t network_mode_ret = wifi_setting_load_network_mode();
    if (network_mode_ret != ESP_OK) {
        ESP_LOGW(TAG, "Network preference preload failed; using Wi-Fi: %s",
                 esp_err_to_name(network_mode_ret));
    }

    const bool usb_transfer_mode = usb_transfer_boot_requested();

    const auto hardware = mypaper::board::initialize_hardware(usb_transfer_mode);
    if (!hardware.display_ready) {
        ESP_LOGE(TAG, "Display init failed");
        esp_restart();
    }

    if (usb_transfer_mode) {
        touch_input_init();
        ESP_LOGI(TAG, "Starting dedicated USB MSC transfer mode");
        esp_err_t usb_ret = usb_msc_mode_run();
        ESP_LOGE(TAG, "USB MSC mode stopped unexpectedly: %s", esp_err_to_name(usb_ret));
        usb_transfer_boot_set(false);
        storage_sdcard_release_usb_medium();
        vTaskDelay(pdMS_TO_TICKS(250));
        esp_restart();
    }

#if CONFIG_ESP_HOSTED_SDIO_HOST_INTERFACE
    // ESP-Hosted is constructed before app_main(). Reserving its two large
    // streaming buffers there changes the internal-memory placement of the
    // EPD LUT and DMA buffers. Defer the reservation until the display has
    // completed those latency-sensitive allocations.
    esp_err_t hosted_rx_ret = esp_hosted_reserve_sdio_rx_buffers();
    if (hosted_rx_ret != ESP_OK) {
        ESP_LOGW(TAG, "Deferred Hosted SDIO RX reservation failed: %s",
                 esp_err_to_name(hosted_rx_ret));
    }
#endif

#if MYPAPER_P4_EPD_DATA_AAAA_HOLD_TEST
    // Static continuity/level test at the panel connector.  No EPD refresh is
    // requested and the high-voltage rails remain off.  0xAAAA means logical
    // D1,D3,...D15 are high while D0,D2,...D14 are low.
    static const gpio_num_t epd_data_pins[16] = {
        GPIO_NUM_5,  GPIO_NUM_49, GPIO_NUM_50, GPIO_NUM_28,
        GPIO_NUM_29, GPIO_NUM_30, GPIO_NUM_31, GPIO_NUM_51,
        GPIO_NUM_52, GPIO_NUM_48, GPIO_NUM_47, GPIO_NUM_46,
        GPIO_NUM_33, GPIO_NUM_32, GPIO_NUM_27, GPIO_NUM_26,
    };
    constexpr uint16_t hold_word = 0xAAAA;
    for (int bit = 0; bit < 16; ++bit) {
        gpio_set_direction(epd_data_pins[bit], GPIO_MODE_OUTPUT);
        gpio_set_level(epd_data_pins[bit], (hold_word >> bit) & 1U);
    }
    ESP_LOGW(TAG,
             "EPD DATA HOLD TEST active: D15..D0=0x%04X; "
             "odd D lines HIGH, even D lines LOW; HV/display refresh disabled",
             hold_word);
    ESP_LOGW(TAG,
             "HIGH: D1/G49 D3/G28 D5/G30 D7/G51 D9/G48 D11/G46 D13/G32 D15/G26");
    ESP_LOGW(TAG,
             "LOW : D0/G5 D2/G50 D4/G29 D6/G31 D8/G52 D10/G47 D12/G33 D14/G27");
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#endif

#if MYPAPER_P4_EPD_SINGLE_REFRESH_TEST
    ESP_LOGW(TAG, "EPD SINGLE-REFRESH TEST: queue exactly one epd_fast full-screen update; UI disabled");
    M5.Display.startWrite();
    M5.Display.setDither(false);
    M5.Display.setEpdMode(epd_mode_t::epd_fast);
    M5.Display.fillScreen(TFT_WHITE);
    M5.Display.display();
    M5.Display.endWrite();

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#endif

    reader_font_init();
    reader_style_init();

#if CONFIG_MYPAPER_USB_MODEM_PROBE
    // Start after M5/EPD initialization so the diagnostic's USB tasks and DMA
    // allocations cannot perturb the display engine's latency-sensitive setup.
    esp_err_t modem_probe_ret = usb_modem_probe_start();
    if (modem_probe_ret != ESP_OK) {
        ESP_LOGE(TAG, "USB modem probe start failed: %s",
                 esp_err_to_name(modem_probe_ret));
    }
#endif

    // M5.Rtc.init();
    // m5::rtc_datetime_t t = M5.Rtc.getDateTime();

    // ESP_LOGI(TAG,
    //          "Ready: %dx%d, Time: %d:%d:%d",
    //          (int)M5.Display.width(),
    //          (int)M5.Display.height(),
    //          t.time.hours,
    //          t.time.minutes,
    //          t.time.seconds);

    touch_input_init();
    launch_home();
#if CONFIG_IDF_TARGET_ESP32S31
    mypaper::board::s31::keys::sync_context(ActivityManager::instance().generation());
    mypaper::board::s31::keys::init();
    mypaper::board::s31::standby::init();
#endif

    // In Always On mode connect without blocking touch/UI startup. The
    // on-demand default still leaves the C6 powered off until an app needs it.
    esp_err_t always_on_ret = wifi_setting_start_always_on();
    if (always_on_ret != ESP_OK) {
        ESP_LOGW(TAG, "Always-on Wi-Fi startup failed: %s", esp_err_to_name(always_on_ret));
    }

    while (true) {
        bool dispatched_touch = false;
#if CONFIG_IDF_TARGET_ESP32S31
        mypaper::board::s31::keys::sync_context(ActivityManager::instance().generation());
#endif
        touch_input_update();

#if CONFIG_IDF_TARGET_ESP32S31
#if CONFIG_MYPAPER_S31_CELLULAR
        if (service_s31_incoming_call()) {
            touch_input_cancel_until_release();
            mypaper::board::s31::standby::note_user_activity();
            continue;
        }
#endif
#else
        if (ml307_voice_take_ring_hint()) {
            ActivityManager::instance().dismiss_overlay(true);
            if (phone_activity_is_current()) phone_activity_notify_ring();
            else launch_phone(true);
        }
#endif

        if (!ActivityManager::instance().is_blocked()) {
            Activity *act = ActivityManager::instance().current();
            if (act) {
                TouchEvent event;
                while (touch_input_pop(&event)) {
                    dispatched_touch = true;
                    auto &am = ActivityManager::instance();
                    act = am.current();
                    if (!act) break;

#if CONFIG_IDF_TARGET_ESP32S31
                    if (mypaper::board::s31::standby::playing_standby()) {
                        if (event.type == TouchEventType::Tap)
                            mypaper::board::s31::standby::handle_media_tap(event.x, event.y);
                        continue;
                    }
#endif
                    if (control_center_handle_touch(event)) break;

                    if (event.type == TouchEventType::Back) {
                        if (act->on_touch(event)) break;
                        if (act->allow_system_back() && am.can_pop()) {
                            am.pop();
                            break;
                        }
                        continue;
                    }

                    if (act->on_touch(event)) break;
                }

#if CONFIG_IDF_TARGET_ESP32S31
                if (!mypaper::board::s31::standby::playing_standby())
#endif
                    control_center_service();
#if CONFIG_IDF_TARGET_ESP32S31
                bluetooth_audio_service();
#endif
                act = ActivityManager::instance().current();
                if (!act) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }

#if CONFIG_IDF_TARGET_ESP32S31
                if (!dispatched_touch) dispatched_touch = mypaper::board::s31::keys::dispatch_one();
#endif
                act = ActivityManager::instance().current();
#if CONFIG_IDF_TARGET_ESP32S31
                if (act && !ActivityManager::instance().is_blocked()) act->loop();
#else
                if (act) act->loop();
#endif
            }
        }

        const bool input_active = dispatched_touch || touch_input_needs_fast_poll();
#if CONFIG_IDF_TARGET_ESP32S31
        if (input_active) mypaper::board::s31::standby::note_user_activity();
#if CONFIG_MYPAPER_S31_CELLULAR
        if (!input_active && !M5.Display.displayBusy()) mypaper::board::s31::notifications::save_pending();
#endif
        if (mypaper::board::s31::standby::service()) {
            mypaper::board::s31::standby::note_user_activity();
            continue;
        }
        // Passive gauge reads only when touch and panel are idle. Internal
        // one-second throttle; no extra task, refresh or charger writes.
        if (!input_active && !M5.Display.displayBusy()) M5.Power.update();
#endif
        // Consume active gestures promptly. S31 samples independently and
        // wakes this idle wait on new input; P4 retains the tick/20ms delay.
        touch_input_wait(input_active);
    }
}
