#pragma once
#include "ui/StatusClock.h"
#include "ui/HeaderLayout.h"
#include "ui/NotificationIcons.h"
#include "ui/reader_style.h"
#include "input/touch_input.h"
#include <algorithm>

namespace reader_header {
constexpr int height = status_clock::header_height;
inline void draw(lgfx::LGFXBase& gfx, int width, const std::string& title,
                 const std::string& progress, ReaderHeaderStyle style) {
    if (!style.has_visible_parts()) return;
    gfx.fillRect(0, 0, width, height, TFT_WHITE);
    int reserve = 16, clock_right = status_clock::left;
    if (style.shows(ReaderHeaderPart::Time)) {
        const auto clock = status_clock::text();
        status_clock::draw(gfx, clock);
        clock_right = status_clock::right_edge(clock);
        reserve = std::max(180, clock_right + 16);
    }
    const int size = system_font::pixel_size();
    constexpr int progress_inset = 5;
    if (style.shows(ReaderHeaderPart::Progress) && !progress.empty()) {
        const int progress_width = system_font::measure(progress);
        reserve = std::max({reserve, 180, progress_width + 16});
        system_font::draw_right(gfx, progress, width - progress_inset,
            system_font::centered_y(progress, status_clock::center_y, size), TFT_BLACK);
    }
    const auto notices = notification_icons::visible();
    if (notices) {
        notification_icons::draw_status(gfx, notices, clock_right, status_clock::center_y);
        reserve = std::max(reserve, clock_right + notification_icons::status_width(notices) + 16);
    }
    if (style.shows(ReaderHeaderPart::Title)) {
        const auto label = system_font::ellipsize(title, std::max(0, width - 2 * reserve));
        system_font::draw_center(gfx, label, width / 2,
            system_font::centered_y(label, status_clock::center_y, size), TFT_BLACK);
    }
    if (style.shows(ReaderHeaderPart::Divider))
        header_layout::draw_separator(gfx, height);
}
struct State {
    std::string clock;
    uint8_t notices = 0;
};

// UI thread only, after prefetch and with no overlay/refresh active.
template<class DrawHeader>
inline void refresh(State &state, DrawHeader draw_header) {
    if (M5.Display.displayBusy() || touch_input_needs_fast_poll()) return;
    const auto style = reader_header_style_get();
    const auto notices = notification_icons::visible();
    if (!style.has_visible_parts()) {
        state = {};
        return;
    }
    const bool show_time = style.shows(ReaderHeaderPart::Time);
    const auto value = show_time ? status_clock::text() : std::string{};
    const bool clock_width_changed = notices && show_time && !state.clock.empty() &&
        state.clock != value && status_clock::right_edge(state.clock) != status_clock::right_edge(value);
    if (state.notices != notices || clock_width_changed) {
        auto &gfx = M5.Display;
        const auto mode = gfx.getEpdMode();
        gfx.startWrite();
        gfx.setEpdMode(lgfx::epd_mode_t::epd_text);
        draw_header();
        gfx.display(0, 0, gfx.width(), height);
        gfx.endWrite();
        gfx.setEpdMode(mode);
        state.notices = notices;
        state.clock = value;
        return;
    }

    auto &previous = state.clock;
    if (!show_time) {
        previous.clear();
        return;
    }
    if (previous.empty() || previous == value) { previous = value; return; }
    auto& gfx = M5.Display;
    const int y = std::max(0, std::min(
        system_font::centered_y(previous, status_clock::center_y, status_clock::pixels),
        system_font::centered_y(value, status_clock::center_y, status_clock::pixels)));
    const int width = std::max(system_font::measure(previous, status_clock::pixels),
                               system_font::measure(value, status_clock::pixels)) + 4;
    const auto mode = gfx.getEpdMode();
    gfx.startWrite();
    gfx.setEpdMode(lgfx::epd_mode_t::epd_text);
    const int clock_height = height - 1 - y; // Leave the separator row intact.
    gfx.fillRect(status_clock::left, y, width, clock_height, TFT_WHITE);
    status_clock::draw(gfx, value);
    gfx.display(status_clock::left, y, width, clock_height);
    gfx.endWrite();
    gfx.setEpdMode(mode);
    previous = value;
}
}
