#pragma once

#include "audio/audio_radio.h"
#include "input/touch_input.h"
#include "ui/AppStatusBarLayout.h"
#include "ui/UiIconData.h"

#include <M5Unified.h>
#include <algorithm>
#include <cstring>

namespace player_output_control {

class Control {
public:
    bool hit(int x, int y) const
    {
        return x >= scale_x(center_x - 52) && x <= scale_x(center_x + 52) &&
               y >= scale_y(center_y - 46) && y <= scale_y(center_y + 46);
    }

    void draw()
    {
        draw_icon(active_icon(), icon_rect());
    }

    void refresh()
    {
        if (M5.Display.displayBusy() || touch_input_needs_fast_poll()) return;
        const auto &icon = active_icon();
        if (_shown == &icon) return;

        const auto rect = icon_rect();
        const auto previous_mode = M5.Display.getEpdMode();
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        draw_icon(icon, rect);
        M5.Display.display(rect.x, rect.y, rect.w, rect.h);
        M5.Display.endWrite();
        M5.Display.setEpdMode(previous_mode);
    }

private:
    static constexpr int center_x = 579;
    static constexpr int center_y = 1135;
    const IconBitmap1bpp *_shown = nullptr;

    static int scale_x(int value) { return value * M5.Display.width() / 684; }
    static int scale_y(int value) { return value * M5.Display.height() / 1216; }

    static const IconBitmap1bpp &active_icon()
    {
        if (audio_radio_get_output_mode() == AUDIO_OUTPUT_USB) return ui_icons::headphones;

        const char *active = audio_radio_get_active_output_name();
        if (std::strcmp(active, "USB") == 0) return ui_icons::headphones;
        if (std::strcmp(active, "BT") == 0) return ui_icons::bluetooth;
        return ui_icons::player_speaker;
    }

    static app_status_bar_layout::Rect icon_rect()
    {
        const int width = std::max(1, scale_x(56));
        const int height = std::max(1, scale_y(50));
        return {scale_x(center_x) - width / 2, scale_y(center_y) - height / 2, width, height};
    }

    void draw_icon(const IconBitmap1bpp &icon, const app_status_bar_layout::Rect &rect)
    {
        M5.Display.fillRect(rect.x, rect.y, rect.w, rect.h, TFT_WHITE);
        draw_icon_1bpp(M5.Display, icon, scale_x(center_x), scale_y(center_y), TFT_BLACK,
                       TFT_WHITE, std::max(1, scale_x(icon.width)),
                       std::max(1, scale_y(icon.height)));
        _shown = &icon;
    }
};

}
