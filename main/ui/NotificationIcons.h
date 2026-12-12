#pragma once

#include "ui/UiIconData.h"
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
#include "boards/MyPaperS31/cellular/NotificationsS31.h"
#endif

namespace notification_icons {
constexpr uint8_t sms = 1, call = 2;
constexpr int slot_width = 28;
constexpr int clock_gap = 10;

constexpr int status_width(uint8_t mask) {
    return (mask & call) ? clock_gap + 2 * slot_width : (mask & sms) ? clock_gap + slot_width : 0;
}

inline uint8_t visible()
{
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
    const auto counts = mypaper::board::s31::notifications::counts();
    return (counts.unread_sms ? sms : 0) | (counts.missed_calls ? call : 0);
#else
    return 0;
#endif
}

inline void draw_bitmap(lgfx::LGFXBase &gfx, const IconBitmap1bpp &icon, int x, int y)
{
    gfx.drawBitmap(x - icon.anchor_x, y - icon.anchor_y, icon.data,
                   icon.width, icon.height, TFT_BLACK, TFT_WHITE);
}

inline void draw_icon(lgfx::LGFXBase &gfx, uint8_t kind, int x, int y)
{
    draw_bitmap(gfx, kind == sms ? ui_icons::notice_sms : ui_icons::notice_call, x, y);
}

inline void draw_status(lgfx::LGFXBase &gfx, uint8_t mask, int clock_right, int y)
{
    const int sms_center = clock_right + clock_gap + slot_width / 2;
    if (mask & sms) draw_bitmap(gfx, ui_icons::status_sms, sms_center, y);
    if (mask & call) draw_bitmap(gfx, ui_icons::notice_call, sms_center + slot_width, y);
}
}
