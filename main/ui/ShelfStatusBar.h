#pragma once
#include "ui/SystemFont.h"
#include "ui/AppStatusBarLayout.h"
#include "ui/StatusClock.h"
#include "ui/BatteryStatus.h"
#include "ui/NotificationIcons.h"
#include "ui/pico_shelf_icons.h"
#include "time/time_basis.h"
#include "wifi/wifi_setting.h"
#include "modem/cellular_network.h"
#include "boards/MyPaperS31/BluetoothRadio.h"
#include <esp_wifi.h>
#include <algorithm>
#include <cstdlib>
#include <ctime>

// Shared with the original bookshelf status strip: 684px reference canvas.
// Keep font metrics, icon coverage rendering and geometry identical on home.
namespace shelf_status_bar {
constexpr int height = status_clock::header_height;
inline uint16_t gray(int v) { return ((v >> 3) << 11) | ((v >> 2) << 5) | (v >> 3); }
inline std::string clock_text() {
    return status_clock::text();
}
inline void draw_clock(const std::string& clock) {
    status_clock::draw(M5.Display, clock);
}
inline bool has_cellular_indicator() {
#if CONFIG_IDF_TARGET_ESP32S31
    return cellular_network_available();
#else
    return false;
#endif
}

constexpr uint32_t wifi_visible = 1u << 3;
constexpr uint32_t cell_visible = 1u << 4;
constexpr uint32_t cell_registered = 1u << 5;
constexpr uint32_t data_visible = 1u << 6;
constexpr uint32_t data_online = 1u << 7;
constexpr uint32_t bluetooth_visible = 1u << 8;
constexpr uint32_t signal_mask = 7u;

constexpr unsigned notices_shift = 9;
inline uint8_t notices(uint32_t state) { return uint8_t(state >> notices_shift); }

inline uint32_t indicator_state() {
    uint32_t state = uint32_t(notification_icons::visible()) << notices_shift;
#if CONFIG_IDF_TARGET_ESP32S31
    if (has_cellular_indicator()) {
        state |= cell_visible;
        if (cellular_network_is_registered()) {
            state |= cell_registered;
            cellular_status_t status{};
            cellular_network_get_status(&status);
            // Only changes of the visible band count trigger a refresh.
            if (status.csq >= 0 && status.csq <= 31) state |= 1u + uint32_t(status.csq) / 8;
        }
        if (wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_CELLULAR) {
            state |= data_visible;
            if (cellular_network_is_online()) state |= data_online;
        }
    }
    if (bluetooth_radio_is_enabled() && bluetooth_audio_connected()) state |= bluetooth_visible;
#endif
    if (!(state & data_visible) && wifi_setting_is_enabled()) state |= wifi_visible;
    return state;
}

inline void draw_cellular(uint32_t state) {
    const int width = M5.Display.width();
    const int label_center = width - 124;
    const int bars_x = width - 104;
    constexpr int px = 22;
    system_font::draw_on_background(M5.Display, "4G", label_center - system_font::measure("4G", px) / 2,
        system_font::centered_y("4G", status_clock::center_y, px), px,
        (state & cell_registered) ? TFT_BLACK : gray(153), TFT_WHITE);
    const int level = int(state & signal_mask);
    for (int bar = 0; bar < 4; ++bar) {
        const int bar_height = 6 * (bar + 1);
        M5.Display.fillRect(bars_x + bar * 6, 51 - bar_height, 4, bar_height,
                            bar < level ? TFT_BLACK : gray(153));
    }
}

inline void draw_wifi(int cx) {
    constexpr int size = 28;
    const int step = (72 << 16) / size, half = step / 2 - (1 << 15);
    // Keep the existing status-strip refresh cadence; no extra radio polling
    // task or refresh is needed for signal strength.
    wifi_ap_record_t ap{};
    const bool connected = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    const int level = !connected ? 0 : ap.rssi >= -60 ? 4 :
                                      ap.rssi >= -70 ? 3 : ap.rssi >= -80 ? 2 : 1;
    const auto* mask = pico_shelf_icons::wifi;
    for (int y = 0; y < size; ++y) {
        lgfx::rgb565_t row[size];
        for (int x = 0; x < size; ++x) {
            int sx = x * step + half, sy = y * step + half;
            int ix = sx >> 16, iy = sy >> 16;
            auto alpha = [&](int px, int py) {
                px = std::clamp(px, 0, 71); py = std::clamp(py, 0, 71);
                int pos = py * 72 + px;
                return (pos & 1) ? mask[pos / 2] & 15 : mask[pos / 2] >> 4;
            };
            int fx = sx & 65535, fy = sy & 65535;
            int upper = (alpha(ix,iy)*(65536-fx)+alpha(ix+1,iy)*fx)>>16;
            int lower = (alpha(ix,iy+1)*(65536-fx)+alpha(ix+1,iy+1)*fx)>>16;
            int a = (upper*(65536-fy)+lower*fy)>>16;
            // The original 72px mask has a dot and three separate arcs,
            // centred on (35.5, 59.5), with radii about 0, 15, 30 and 45.
            // Classify radially so the ends of each arc keep the same colour.
            const int dx = (sx >> 15) - 71, dy = (sy >> 15) - 119;
            const int radius2 = dx*dx + dy*dy;
            const int band = radius2 < 225 ? 1 : radius2 < 2025 ? 2 :
                             radius2 < 5625 ? 3 : 4;
            const int ink = band <= level ? 0 : 153;
            int blended = (255*(15-a)+ink*a+7)/15;
            row[x] = gray((blended >> 4) * 17);
        }
        M5.Display.pushImage(cx-size/2, 40-size/2+y, size, 1, row);
    }
}
inline void draw_network(uint32_t state) {
    const int width = M5.Display.width();
    const bool cellular = state & cell_visible;
    const bool bluetooth = state & bluetooth_visible;
    // Include the Bluetooth slot when clearing a disconnected icon on a partial redraw.
    const int left = app_status_bar_layout::network_left(width, cellular, true);
    M5.Display.fillRect(left, 24, width - 78 - left, 32, TFT_WHITE);
    if (bluetooth) {
        const int x = app_status_bar_layout::bluetooth_center(width, cellular,
                                                              state & (wifi_visible | data_visible));
        draw_icon_1bpp(M5.Display, ui_icons::bluetooth_status, x, status_clock::center_y);
    }
    if (cellular) draw_cellular(state);
    const int transport_x = app_status_bar_layout::transport_center(width, cellular);
    if (state & data_visible) {
        const uint16_t ink = (state & data_online) ? TFT_BLACK : gray(153);
        draw_icon_1bpp(M5.Display, ui_icons::mobile_data,
                       transport_x, status_clock::center_y, ink);
    } else if (state & wifi_visible) {
        draw_wifi(transport_x);
    }
}

inline void draw_battery() {
    const int x = M5.Display.width() - 78;
    M5.Display.drawRect(x, 29, 40, 22, TFT_BLACK);
    M5.Display.fillRect(x+42, 36, 5, 8, TFT_BLACK);
    battery_status::draw_fill(x+4, 33, 32, 14);
    // The right margin leaves room beside the cap without covering the fill.
    M5.Display.fillRect(x+51, 28, 17, 24, TFT_WHITE);
    if (battery_status::charging()) battery_status::draw_charging_mark(x+52, 30);
}
inline std::string draw(uint32_t state = indicator_state()) {
    const auto clock = clock_text();
    draw_clock(clock);
    draw_network(state);
    if (const auto mask = notices(state))
        notification_icons::draw_status(M5.Display, mask, status_clock::right_edge(clock), status_clock::center_y);
    draw_battery();
    return clock;
}
}
