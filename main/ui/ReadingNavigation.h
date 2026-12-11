#pragma once
// Navigation adapted from read-pico-reader's portrait UI.
// Copyright 2026 mindreset. SPDX-License-Identifier: Apache-2.0
#include "ui/ReadingNavigationLayout.h"
#include "ui/BottomTabBar.h"
#include "ui/pico_shelf_icons.h"
#include <algorithm>

namespace reading_navigation {
enum class Tab { Home, Bookshelf, Files, Settings };
inline uint16_t gray(int v) { return ((v>>3)<<11)|((v>>2)<<5)|(v>>3); }
inline void icon(const uint8_t* mask, int cx, int cy) {
    constexpr int size = bottom_tab_layout::icon_size;
    constexpr int step = (72 << 16) / size, half = step / 2 - (1 << 15);
    for (int y=0; y<size; ++y) {
        lgfx::rgb565_t row[size];
        for (int x=0; x<size; ++x) {
            const int sx=x*step+half, sy=y*step+half, ix=sx>>16, iy=sy>>16;
            auto alpha = [&](int px,int py) {
                const int at=std::clamp(py,0,71)*72+std::clamp(px,0,71);
                return (at&1) ? mask[at/2]&15 : mask[at/2]>>4;
            };
            const int fx=sx&65535, fy=sy&65535;
            const int upper=(alpha(ix,iy)*(65536-fx)+alpha(ix+1,iy)*fx)>>16;
            const int lower=(alpha(ix,iy+1)*(65536-fx)+alpha(ix+1,iy+1)*fx)>>16;
            const int a=(upper*(65536-fy)+lower*fy)>>16;
            row[x]=gray((((255*(15-a)+7)/15)>>4)*17);
        }
        M5.Display.pushImage(cx-size/2,cy-size/2+y,size,1,row);
    }
}
inline void draw(Tab selected) {
    using ui_locale::TextId;
    constexpr bottom_tab_bar::Tab<uint8_t> tabs[] = {
        {TextId::FileNavHome, pico_shelf_icons::house},
        {TextId::Bookshelf, pico_shelf_icons::library_big},
        {TextId::Files, pico_shelf_icons::folder_open},
        {TextId::Settings, pico_shelf_icons::sliders_horizontal},
    };
    static_assert(sizeof(tabs) / sizeof(tabs[0]) == reading_navigation_layout::strip.count);
    bottom_tab_bar::draw(tabs, int(selected), icon);
}
}
