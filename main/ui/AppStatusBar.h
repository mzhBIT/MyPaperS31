#pragma once
#include "ui/AppStatusBarLayout.h"
#include "ui/HeaderLayout.h"
#include "ui/ShelfStatusBar.h"
#include "input/touch_input.h"
#include <string_view>

// Home geometry and icon rendering, plus a centred, collision-safe app title.
namespace app_status_bar {
constexpr int height=app_status_bar_layout::height;
static_assert(height==shelf_status_bar::height);
inline std::string fit(std::string text,int width,int px) {
    if(width<=0)return {};
    if(system_font::measure(text,px)<=width)return text;
    const std::string suffix="...";
    if(system_font::measure(suffix,px)>width)return {};
    while(!text.empty() && system_font::measure(text+suffix,px)>width) {
        size_t at=text.size()-1;
        while(at && (static_cast<unsigned char>(text[at])&0xc0)==0x80)--at;
        text.resize(at);
    }
    return text+suffix;
}
class State {
    std::string _clock;
    uint32_t _last_draw=0,_last_check=0;
    uint32_t _indicators=0;
    bool _charging=false;
    bool _with_separator=true;
public:
    void draw(const std::string& title, bool with_separator=true) {
        _with_separator=with_separator;
        M5.Display.fillRect(0,0,M5.Display.width(),height,TFT_WHITE);
        _indicators=shelf_status_bar::indicator_state();
        _clock=shelf_status_bar::draw(_indicators);
        const auto box=app_status_bar_layout::title(M5.Display.width(),
            status_clock::right_edge(_clock),
            _indicators & shelf_status_bar::cell_visible, _indicators & shelf_status_bar::bluetooth_visible,
            notification_icons::status_width(shelf_status_bar::notices(_indicators)));
        const auto label=fit(title,box.w,app_status_bar_layout::pixels);
        system_font::draw_on_background(M5.Display,label,
            M5.Display.width()/2-system_font::measure(label,app_status_bar_layout::pixels)/2,
            system_font::centered_y(label,app_status_bar_layout::center_y,app_status_bar_layout::pixels),
            app_status_bar_layout::pixels,TFT_BLACK,TFT_WHITE);
        if (_with_separator) header_layout::draw_separator(M5.Display, height);
        _charging=battery_status::charging();
        _last_draw=_last_check=lgfx::millis();
    }
    void refresh(const char* title) {
        const uint32_t now=lgfx::millis();
        if(uint32_t(now-_last_check)<1000 || M5.Display.displayBusy() || touch_input_needs_fast_poll())return;
        _last_check=now;
        if(uint32_t(now-_last_draw)<60000 && _clock==status_clock::text() &&
            _indicators==shelf_status_bar::indicator_state() && _charging==battery_status::charging())return;
        const auto previous=M5.Display.getEpdMode();
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        draw(title, _with_separator);
        M5.Display.display(0,0,M5.Display.width(),height);
        M5.Display.endWrite();
        M5.Display.setEpdMode(previous);
    }
};
}
