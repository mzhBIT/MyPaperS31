#include "ui/ControlCenter.h"
#include "activities/ActivityManager.h"
#include "audio/audio_radio.h"
#include "frontlight/frontlight.h"
#include "ui/FrontlightControls.h"
#include "ui/BatteryStatus.h"
#include "ui/HeaderLayout.h"
#include "ui/SystemFont.h"
#include "ui/UiLocale.h"
#include "ui/home_status_icons.h"
#include "ui/icon_bitmap_1bpp.h"
#include "boards/MyPaperS31/BluetoothRadio.h"
#include "modem/cellular_network.h"
#include "wifi/wifi_setting.h"
#include <M5Unified.h>
#include <lgfx/v1/platforms/esp32/Panel_EPD_2D.hpp>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <nvs.h>
#include <algorithm>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <sdkconfig.h>
#if CONFIG_IDF_TARGET_ESP32S31
#include "boards/MyPaperS31/StandbyS31.h"
#if CONFIG_MYPAPER_S31_CELLULAR
#include "boards/MyPaperS31/cellular/PhoneCallS31.h"
#endif
#endif

namespace {
bool pending = false;
uint32_t pending_generation = 0;

enum class Radio { Wifi, Bluetooth, Data, Count };
std::atomic<Radio> radio_job{Radio::Count};

bool radio_available(Radio radio) {
#if CONFIG_IDF_TARGET_ESP32S31
    if (wifi_setting_airplane_mode()) return false;
    if (radio == Radio::Bluetooth) return bluetooth_radio_available();
    if (wifi_setting_uplink_busy()) return false;
    if (radio == Radio::Wifi) return true;
    if (radio == Radio::Data) return cellular_network_available();
#else
    (void)radio;
#endif
    return false;
}

bool radio_enabled(Radio radio) {
    const auto mode = wifi_setting_get_network_mode();
    switch (radio) {
        case Radio::Wifi: return mode == WIFI_SETTING_NETWORK_WIFI;
        case Radio::Bluetooth: return bluetooth_radio_is_enabled();
        case Radio::Data: return mode == WIFI_SETTING_NETWORK_CELLULAR;
        default: return false;
    }
}

unsigned radio_state() {
    unsigned state = unsigned(radio_job.load()) << 6;
    for (int i = 0; i < int(Radio::Count); ++i) {
        const auto radio = Radio(i);
        if (radio_enabled(radio)) state |= 1u << i;
        if (radio_available(radio)) state |= 1u << (i + 3);
    }
    return state;
}

void toggle_radio(Radio radio) {
    if (!radio_available(radio)) return;
    Radio idle = Radio::Count;
    if (!radio_job.compare_exchange_strong(idle, radio)) return;
    const auto result = xTaskCreate([](void *) {
        const auto radio = radio_job.load();
        const bool enabled = !radio_enabled(radio);
        const auto result = radio == Radio::Bluetooth
            ? bluetooth_radio_set_enabled(enabled)
            : wifi_setting_set_uplink_enabled(radio == Radio::Wifi ? WIFI_SETTING_NETWORK_WIFI
                                                                 : WIFI_SETTING_NETWORK_CELLULAR, enabled);
        if (result != ESP_OK) ESP_LOGW("CONTROL_CENTER", "wireless toggle failed: %s", esp_err_to_name(result));
        radio_job.store(Radio::Count);
        vTaskDelete(nullptr);
    }, "cc_wireless", 6144, nullptr, 4, nullptr);
    if (result != pdPASS) {
        radio_job.store(Radio::Count);
        ESP_LOGW("CONTROL_CENTER", "could not start wireless control task");
    }
}

constexpr uint8_t swipe_flag = 1, memory_flag = 2;
uint8_t preferences = swipe_flag | memory_flag;

esp_err_t save_preference(uint8_t flag, bool enabled) {
    const uint8_t next = enabled ? preferences | flag : preferences & ~flag;
    if (next == preferences) return ESP_OK;
    nvs_handle_t handle;
    auto result = nvs_open("system_ui", NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_u8(handle, "control_center", next);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result == ESP_OK) preferences = next;
    return result;
}

class ControlCenter final : public Activity {
    using Kind = frontlight_controls::Kind;
public:
    ~ControlCenter() override { save(); heap_caps_free(_snapshot); }
    bool capture() {
        auto* panel = static_cast<lgfx::Panel_EPD_2D*>(M5.Display.getPanel());
        const auto cfg = panel->config();
        _width = cfg.panel_width; _height = cfg.panel_height;
        _rotation = M5.Display.getRotation();
        const size_t bytes = size_t(cfg.memory_width) * cfg.memory_height / 2;
        _snapshot = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        return _snapshot && panel->copyPhysicalGrayscale4(_snapshot, bytes);
    }
    void on_create() override {
        _sequence = touch_input_contact().sequence;
        _previous_mode = M5.Display.getEpdMode();
        _battery_level = read_battery();
        _battery_charging = battery_status::charging();
        _free_psram_kb = read_free_psram();
        _free_sram_kb = read_free_sram();
        _volume = audio_radio_get_volume();
        _font_px = std::clamp(system_font::pixel_size(), 16, 32);
        _line_height = system_font::line_height(_font_px);
        _radio_state = radio_state();
        while (_font_px > 16 && panel_height() > M5.Display.height())
            _line_height = system_font::line_height(--_font_px);
        _last_battery_check = lgfx::millis();
        draw();
    }
    void on_overlay_dismiss(bool restore) override {
        save();
        if (restore && _snapshot) {
            M5.Display.waitDisplay();
            M5.Display.startWrite();
            if (M5.Display.getPanel()->writePhysicalGrayscale4(_snapshot, _width, _height, _rotation)) {
                // The covered page can contain gray covers/photos or text.
                M5.Display.setEpdMode(epd_mode_t::epd_hd);
                M5.Display.display(0, 0, M5.Display.width(), panel_height());
            }
            M5.Display.endWrite();
        }
        M5.Display.setEpdMode(_previous_mode);
        touch_input_cancel_until_release();
    }
    bool on_key(int key) override {
        if (key == APP_KEY_BACK || key == APP_KEY_OK) { _closing = true; return true; }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            adjust_step(_focus, key == APP_KEY_UP ? 1 : -1);
            save(); return true;
        }
        return true;
    }
    bool on_cover_home_key() override { _closing = true; return true; }
    bool on_navigation_key(int) override { return true; }
    bool allow_system_home() const override { return false; }
    bool on_touch(const TouchEvent& event) override {
        int row = _drag >= 0 ? _drag : slider_hit(event.start_x, event.start_y);
        if (row < 0 && event.type == TouchEventType::Tap) row = slider_hit(event.x, event.y);
        if (row >= 0) {
            preview(row, event.y);
            if (!touch_input_contact().down) { _drag = -1; save(); }
            return true;
        }
        if (event.type == TouchEventType::Back || event.type == TouchEventType::SwipeUp ||
            event.type == TouchEventType::SwipeUpLeft || event.type == TouchEventType::SwipeUpRight) {
            _closing = true; return true;
        }
        if (event.type == TouchEventType::Tap) {
            if (header_layout::right_hit(event.x, event.y, M5.Display.width(), 90)) {
#if CONFIG_IDF_TARGET_ESP32S31
                _shutdown = true;
#else
                _closing = true;
#endif
            } else if (event.y >= panel_height()) {
                _closing = true;
            } else {
                const auto radio = radio_hit(event.x, event.y);
                if (radio != Radio::Count) toggle_radio(radio);
            }
        }
        return true; // No overlay contact falls through to the covered app.
    }
    void loop() override {
        const auto contact = touch_input_contact();
        if (!_closing && contact.down && contact.sequence != _sequence) {
            _sequence = contact.sequence;
            _drag = slider_hit(contact.start_x, contact.start_y);
            if (_drag >= 0) touch_input_claim_contact();
        }
        if (_drag >= 0) {
            preview(_drag, contact.y);
            if (!contact.down) { _drag = -1; save(); }
        }
        if (M5.Display.displayBusy()) return;
#if CONFIG_IDF_TARGET_ESP32S31
        if (_shutdown) {
            // Dismiss first: an overlay prevents standby, and dismiss changes
            // the activity generation. Request against the resulting page.
            ActivityManager::instance().dismiss_overlay(true);
            mypaper::board::s31::standby::request_shutdown();
            return; // The overlay (this) has been deleted.
        }
#endif
        if (_closing) { ActivityManager::instance().pop(); return; }
        if (_drag < 0) sync_volume();
        const unsigned wireless = radio_state();
        if (wireless != _radio_state) {
            _radio_state = wireless;
            _dirty |= RADIO_DIRTY;
        }
        if (!contact.down && uint32_t(lgfx::millis()-_last_battery_check) >= 1000) {
            _last_battery_check = lgfx::millis();
            const int level = read_battery();
            if (level != _battery_level) { _battery_level = level; _dirty |= BATTERY_DIRTY; }
            const bool charging = battery_status::charging();
            if (charging != _battery_charging) { _battery_charging = charging; _dirty |= BATTERY_DIRTY; }
            if (control_center_memory_visible()) {
                const size_t free_psram = read_free_psram();
                const size_t free_sram = read_free_sram();
                if (free_psram != _free_psram_kb || free_sram != _free_sram_kb) {
                    _free_psram_kb = free_psram;
                    _free_sram_kb = free_sram;
                    _dirty |= PSRAM_DIRTY;
                }
            }
        }
        if (_dirty && (_drag < 0 || uint32_t(lgfx::millis()-_last_draw) >= 160)) {
            M5.Display.startWrite();
            M5.Display.setEpdMode(epd_mode_t::epd_text);
            int top=panel_height(), bottom=0;
            for (int row=0; row<rows(); ++row) if (_dirty & (1u<<row)) {
                draw_slider(row); top=std::min(top,sliders_top()); bottom=std::max(bottom,battery_y());
            }
            if (_dirty & RADIO_DIRTY) {
                draw_radios(); top=std::min(top,radio_top()); bottom=std::max(bottom,radio_top()+radio_height);
            }
            if (_dirty & BATTERY_DIRTY) {
                draw_battery(); top=std::min(top,battery_y()); bottom=std::max(bottom,battery_y()+battery_height());
            }
            if (_dirty & PSRAM_DIRTY) {
                draw_psram(); top=std::min(top,psram_y()); bottom=std::max(bottom,psram_y()+battery_height());
            }
            if (bottom > top) M5.Display.display(0, top, M5.Display.width(), bottom-top);
            M5.Display.endWrite();
            _dirty = false; _last_draw = lgfx::millis();
        }
    }
private:
    uint8_t* _snapshot = nullptr;
    uint16_t _width = 0, _height = 0;
    uint8_t _rotation = 0;
    epd_mode_t _previous_mode = epd_mode_t::epd_text;
    uint32_t _sequence = 0, _last_draw = 0;
    uint32_t _last_battery_check = 0;
    int _battery_level = -1;
    bool _battery_charging = false;
    size_t _free_psram_kb = 0;
    size_t _free_sram_kb = 0;
    static constexpr unsigned BATTERY_DIRTY = 1u << 3;
    static constexpr unsigned PSRAM_DIRTY = 1u << 4;
    static constexpr unsigned RADIO_DIRTY = 1u << 5;
    int _volume = 0;
    int _font_px = 0, _line_height = 0;
    bool _volume_pending = false;
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
    bool _volume_targets_call = false;
#endif
    bool _frontlight_unsaved = false, _closing = false;
    bool _shutdown = false;
    int _drag = -1, _focus = 0;
    unsigned _dirty = 0, _radio_state = 0;

    static int volume_row() { return frontlight_controls::has_temperature() ? 2 : 1; }
    static int rows() { return volume_row() + 1; }
    static constexpr int margin = 24;
    static constexpr int radio_height = 78;
    static constexpr int radio_top() { return header_layout::height + 16; }
    static int column_width(int count) { return (M5.Display.width() - 2 * margin) / count; }
    static int column_x(int index, int count) { return margin + index * column_width(count); }
    static int column_center(int index, int count) { return column_x(index, count) + column_width(count) / 2; }
    static int radio_width() { return std::min(96, column_width(int(Radio::Count)) - 12); }
    static int sliders_top() { return radio_top() + radio_height + 20; }
    int rail_top() const { return sliders_top() + _line_height + 24; }
    int rail_height() const {
        const int footer = battery_height() * (control_center_memory_visible() ? 2 : 1);
        const int available = M5.Display.height() - rail_top() - _line_height - footer - 72;
        return std::clamp(available, 60, 264);
    }
    int rail_bottom() const { return rail_top() + rail_height(); }
    int battery_y() const { return rail_bottom() + _line_height + 42; }
    int battery_height() const { return _line_height + 18; }
    int psram_y() const { return battery_y() + battery_height(); }
    int panel_height() const {
        return psram_y() + (control_center_memory_visible() ? battery_height() : 0) + 24;
    }
    static size_t read_free_psram() {
        return heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
    }
    static size_t read_free_sram() {
        return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024;
    }
    static int read_battery() {
        return battery_status::available() ? std::clamp<int>(M5.Power.getBatteryLevel(), 0, 100) : -1;
    }
    void draw_battery() {
        M5.Display.fillRect(0, battery_y(), M5.Display.width(), battery_height(), TFT_WHITE);
        const int y = battery_y() + (battery_height() - _line_height) / 2;
        system_font::draw_left_sized(M5.Display, ui_locale::text(ui_locale::TextId::BatteryLevel), 24, y, _font_px);
        const std::string label = _battery_level >= 0 ? std::to_string(_battery_level)+"%" : "--%";
        system_font::draw_right_sized(M5.Display, label, M5.Display.width()-24, y, _font_px);
        if (_battery_charging) battery_status::draw_charging_mark(
            M5.Display.width()-24-system_font::measure(label, _font_px)-24,
            y+(_line_height-20)/2);
    }
    void draw_psram() {
        M5.Display.fillRect(0, psram_y(), M5.Display.width(), battery_height(), TFT_WHITE);
        const std::string label = ui_locale::text(ui_locale::TextId::FreeMemory);
        const std::string value = std::to_string(_free_psram_kb)+"KB/"+std::to_string(_free_sram_kb)+"KB";
        int px=_font_px;
        while(px>16) {
            const int measured=system_font::measure(label,px)+system_font::measure(value,px);
            const int available=M5.Display.width()-72;
            if(measured<=available) break;
            px=std::max(16,std::min(px-1,int(int64_t(px)*available/measured)-1));
        }
        const int y=psram_y()+(battery_height()-system_font::line_height(px))/2;
        system_font::draw_left_sized(M5.Display, label, 24, y, px);
        system_font::draw_right_sized(M5.Display, value, M5.Display.width()-24, y, px);
    }
    static Radio radio_hit(int x, int y) {
        if (y >= radio_top() && y < radio_top() + radio_height) {
            for (int i = 0; i < int(Radio::Count); ++i) {
                const int center = column_center(i, int(Radio::Count));
                if (std::abs(x - center) <= radio_width() / 2 + 10) return Radio(i);
            }
        }
        return Radio::Count;
    }

    int slider_hit(int x, int y) const {
        if (y < rail_top() - 18 || y > rail_bottom() + 18) return -1;
        for (int i = 0; i < rows(); ++i) {
            if (std::abs(x - column_center(i, rows())) <= std::min(54, column_width(rows()) / 2)) return i;
        }
        return -1;
    }
    void sync_volume() {
        const int volume = audio_radio_get_volume();
        if (volume == _volume) return;
        _volume = volume;
        _dirty |= 1u << volume_row();
    }
    void save() {
        if (_frontlight_unsaved) {
            frontlight_save_settings();
            _frontlight_unsaved = false;
        }
        if (_volume_pending) {
            _volume_pending = false;
            // Commit once per gesture. A completed call must not make a
            // pending slider change fall through to the media volume.
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
            namespace phone = mypaper::board::s31::phone;
            const int call_volume = phone::call_volume();
            if (_volume_targets_call != (call_volume >= 0)) {
                sync_volume();
                return;
            }
            const int previous = _volume_targets_call ? call_volume : audio_radio_get_volume();
#else
            const int previous = audio_radio_get_volume();
#endif
            if (_volume != previous) {
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
                const esp_err_t result = _volume_targets_call ? phone::set_call_volume(_volume)
                                                              : audio_radio_set_volume(_volume);
#else
                const esp_err_t result = audio_radio_set_volume(_volume);
#endif
                if (result != ESP_OK)
                    ESP_LOGW("CONTROL_CENTER", "volume adjustment failed: %s", esp_err_to_name(result));
            }
            sync_volume();
        }
    }
    void adjust_step(int row, int direction) {
        const int step = row == volume_row() ? 10 : frontlight_controls::step(Kind(row));
        adjust(row, value(row) + direction * step);
    }
    int value(int row) const {
        return row == volume_row() ? _volume * 10 : frontlight_controls::value(Kind(row));
    }
    void adjust(int row, int next) {
        next = std::clamp(next, 0, 1000);
        _focus = row;
        if (row == volume_row()) {
            const int volume = (next + 5) / 10;
            if (_volume == volume) return;
            _volume = volume;
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
            if (!_volume_pending) _volume_targets_call = mypaper::board::s31::phone::call_volume() >= 0;
#endif
            _volume_pending = true;
        } else {
            if (next == value(row)) return;
            frontlight_controls::preview(Kind(row), next);
            _frontlight_unsaved = true;
        }
        _dirty |= 1u << row;
    }
    void preview(int row, int y) { adjust(row, (rail_bottom() - y) * 1000 / rail_height()); }

    void draw_column_text(std::string label, int x, int y, int max_width) const {
        int px = _font_px;
        int width = system_font::measure(label, px);
        while (width > max_width && px > 16) width = system_font::measure(label, --px);
        system_font::draw_left_sized(M5.Display, label, x - width / 2,
                                     system_font::centered_y(label, y, px), px);
    }

    void draw_slider(int row) const {
        auto &display = M5.Display;
        const int center = column_center(row, rows());
        const int width = column_width(rows());
        const int top = rail_top(), bottom = rail_bottom();
        const int thumb = bottom - std::clamp(value(row), 0, 1000) * rail_height() / 1000;
        const bool volume = row == volume_row();
        const char *title = volume ? ui_locale::text(ui_locale::TextId::Volume)
                                   : frontlight_controls::title(Kind(row));
        const std::string label = volume ? std::to_string(_volume) + "%" : frontlight_controls::label(Kind(row));
        display.fillRect(column_x(row, rows()), sliders_top(), width, battery_y() - sliders_top(), TFT_WHITE);
        draw_column_text(title, center, sliders_top() + _line_height / 2, width - 12);
        display.drawRoundRect(center - 9, top - 8, 18, bottom - top + 16, 8, TFT_BLACK);
        display.fillRoundRect(center - 6, thumb, 12, bottom - thumb + 5, 4, TFT_BLACK);
        display.fillCircle(center, thumb, 17, TFT_WHITE);
        display.drawCircle(center, thumb, 17, TFT_BLACK);
        display.fillCircle(center, thumb, 6, TFT_BLACK);
        draw_column_text(label, center, bottom + 26 + _line_height / 2, width - 12);
    }

    static void draw_radio_icon(Radio radio, int x, int y, uint16_t ink, uint16_t background) {
        auto &display = M5.Display;
        if (radio == Radio::Wifi) {
            static constexpr IconBitmap1bpp icon{home_status_icons::wifi, 48, 48, 6, 288, 24, 24};
            draw_icon_1bpp(display, icon, x, y, ink, background, 42, 42);
        } else if (radio == Radio::Bluetooth) {
            for (int stroke = -1; stroke <= 1; ++stroke) {
                const int c = x + stroke;
                display.drawFastVLine(c, y - 21, 43, ink);
                display.drawLine(c, y - 21, c + 12, y - 11, ink);
                display.drawLine(c + 12, y - 11, c - 12, y + 12, ink);
                display.drawLine(c - 12, y - 12, c + 12, y + 11, ink);
                display.drawLine(c + 12, y + 11, c, y + 21, ink);
            }
        } else {
            for (const int direction : {1, -1}) {
                const int center = x - 5 * direction;
                const int tip = y - 19 * direction;
                const int shoulder = tip + 13 * direction;
                const int tail = tip + 32 * direction;
                display.fillTriangle(center, tip, center - 9 * direction, shoulder, center, shoulder, ink);
                display.fillRect(std::min(center, center - 3 * direction), std::min(shoulder, tail),
                                 4, 20, ink);
            }
        }
    }

    void draw_radios() const {
        auto &display = M5.Display;
        display.fillRect(0, radio_top(), display.width(), radio_height, TFT_WHITE);
        const auto changing = Radio(_radio_state >> 6);
        for (int i = 0; i < int(Radio::Count); ++i) {
            const int width = radio_width(), x = column_center(i, int(Radio::Count));
            const bool available = _radio_state & (1u << (i + 3));
            const bool waiting = changing == Radio(i);
            const bool on = available && !waiting && (_radio_state & (1u << i));
            const uint16_t ink = !available || waiting ? TFT_DARKGRAY : on ? TFT_WHITE : TFT_BLACK;
            const uint16_t background = on ? TFT_BLACK : TFT_WHITE;
            if (on) display.fillRoundRect(x - width / 2, radio_top(), width, radio_height, 18, background);
            else display.drawRoundRect(x - width / 2, radio_top(), width, radio_height, 18, ink);
            draw_radio_icon(Radio(i), x, radio_top() + radio_height / 2, ink, background);
        }
    }

    void draw() {
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        M5.Display.fillRect(0, 0, M5.Display.width(), panel_height(), TFT_WHITE);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::ControlCenter),
            M5.Display.width()/2, header_layout::text_y());
#if CONFIG_IDF_TARGET_ESP32S31
        // Vector power symbol: independent of the selected font/subset.
        const int cx = M5.Display.width()-45, cy = header_layout::height/2;
        for (int r=12; r<=14; ++r) M5.Display.drawCircle(cx, cy+2, r, TFT_BLACK);
        M5.Display.fillRect(cx-7, cy-14, 15, 13, TFT_WHITE);
        M5.Display.fillRoundRect(cx-1, cy-16, 3, 19, 1, TFT_BLACK);
#else
        // P4 has no implemented hardware power-cut path; do not substitute sleep.
        system_font::draw_right(M5.Display, "x", M5.Display.width()-28, header_layout::text_y());
#endif
        header_layout::draw_separator(M5.Display);
        draw_radios();
        for (int row=0; row<rows(); ++row) draw_slider(row);
        draw_battery();
        if (control_center_memory_visible()) draw_psram();
        M5.Display.drawFastHLine(0, panel_height()-1, M5.Display.width(), TFT_BLACK);
        M5.Display.fillRoundRect(M5.Display.width()/2-30, panel_height()-14, 60, 4, 2, TFT_BLACK);
        M5.Display.display(0, 0, M5.Display.width(), panel_height());
        M5.Display.endWrite();
        _dirty = false; _last_draw = lgfx::millis();
    }
};
}

void control_center_load_preferences() {
    nvs_handle_t handle;
    if (nvs_open("system_ui", NVS_READONLY, &handle) != ESP_OK) return;
    (void)nvs_get_u8(handle, "control_center", &preferences);
    nvs_close(handle);
}

bool control_center_radio_busy() { return radio_job.load() != Radio::Count; }
bool control_center_swipe_enabled() { return preferences & swipe_flag; }
bool control_center_memory_visible() { return preferences & memory_flag; }
esp_err_t control_center_set_swipe_enabled(bool enabled) { return save_preference(swipe_flag, enabled); }
esp_err_t control_center_set_memory_visible(bool visible) { return save_preference(memory_flag, visible); }

bool control_center_handle_touch(const TouchEvent& event) {
    if (!control_center_swipe_enabled()) return false;
    auto& manager = ActivityManager::instance();
    if (manager.has_overlay()) return false;
    if (pending) return true;
    if (event.start_y < 0 || event.start_y > 48 || event.dy < 64 || event.dy < std::abs(event.dx)) return false;
    if (event.type != TouchEventType::SwipeDown && event.type != TouchEventType::SwipeDownLeft &&
        event.type != TouchEventType::SwipeDownRight) return false;
    pending = true;
    pending_generation = manager.generation();
    touch_input_cancel_until_release();
    return true;
}

void control_center_service() {
    if (!pending) return;
    auto& manager = ActivityManager::instance();
    if (manager.generation() != pending_generation || manager.has_overlay()) { pending = false; return; }
    if (manager.is_blocked() || M5.Display.displayBusy()) return;
    pending = false;
    auto* center = new (std::nothrow) ControlCenter();
    if (!center || !center->capture() || !manager.show_overlay(center)) {
        delete center;
        ESP_LOGW("CONTROL_CENTER", "cannot open: snapshot unavailable");
    }
}
