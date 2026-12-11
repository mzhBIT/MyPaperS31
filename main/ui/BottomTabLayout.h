#pragma once

namespace bottom_tab_layout {
constexpr int height = 120;
constexpr int icon_size = 44;
constexpr int icon_center = 45;
constexpr int indicator_width = 56;
constexpr int indicator_height = 5;
constexpr int label_center = 84;
constexpr int label_ink_top = 73;

struct Layout {
    int width, screen_height, count;

    constexpr int top() const { return screen_height - height; }
    constexpr int center_x(int tab) const { return (2 * tab + 1) * width / (2 * count); }
    constexpr int label_width() const { return width / count - 12; }

    constexpr int tab_at(int x, int y) const {
        return x >= 0 && x < width && y >= top() && y < screen_height
            ? x * count / width : -1;
    }
};
}
