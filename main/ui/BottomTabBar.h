#pragma once

#include "ui/BookshelfFontFit.h"
#include "ui/BookshelfLayout.h"
#include "ui/BottomTabLayout.h"
#include "ui/SystemFont.h"
#include "ui/UiLocale.h"
#include "ui/icon_bitmap_1bpp.h"

namespace bottom_tab_bar {
template<class Icon>
struct Tab {
    ui_locale::TextId label;
    const Icon *icon;
};

template<class Icon, size_t Count>
inline bottom_tab_layout::Layout layout(const Tab<Icon> (&)[Count]) {
    return {M5.Display.width(), M5.Display.height(), int(Count)};
}

inline int fit_label(const std::string &label, int preferred, int width) {
    static bookshelf_font_fit::Cache font_cache;
    return font_cache.fit(label, preferred, width, system_font::generation(),
        [](const std::string &value, int pixels) { return system_font::measure(value, pixels); });
}

template<class Icon, size_t Count, class DrawIcon>
inline void draw(const Tab<Icon> (&tabs)[Count], int selected, DrawIcon draw_icon) {
    namespace n = bottom_tab_layout;
    auto &display = M5.Display;
    const auto bar = layout(tabs);
    const int top = bar.top();
    display.fillRect(0, top, bar.width, n::height, TFT_WHITE);
    constexpr uint16_t divider_gray = 0xA514;
    display.drawFastHLine(0, top, bar.width, divider_gray);
    display.fillRect(bar.center_x(selected) - n::indicator_width / 2, top + 1,
                     n::indicator_width, n::indicator_height, TFT_BLACK);

    const int preferred = bookshelf_layout::ui_font_pixels(17, system_font::pixel_size());
    for (int i = 0; i < bar.count; ++i) {
        const int cx = bar.center_x(i);
        draw_icon(tabs[i].icon, cx, top + n::icon_center);
        const std::string label = ui_locale::text(tabs[i].label);
        const int px = fit_label(label, preferred, bar.label_width());
        const int cy = top + std::max(n::label_center,
            n::label_ink_top + (system_font::ink_height(label, px) + 1) / 2);
        system_font::draw_on_background(display, label, cx - system_font::measure(label, px) / 2,
            system_font::centered_y(label, cy, px), px, TFT_BLACK, TFT_WHITE);
    }
}

template<size_t Count>
inline void draw(const Tab<IconBitmap1bpp> (&tabs)[Count], int selected) {
    draw(tabs, selected, [](const IconBitmap1bpp *icon, int x, int y) {
        draw_icon_1bpp(M5.Display, *icon, x, y);
    });
}
}
