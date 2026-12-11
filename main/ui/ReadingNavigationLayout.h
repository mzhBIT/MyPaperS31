#pragma once
// Portrait coordinates adapted from read-pico-reader.
// Copyright 2026 mindreset. SPDX-License-Identifier: Apache-2.0

#include "ui/BottomTabLayout.h"

// Shared portrait navigation strip for reading home, bookshelf and files.
namespace reading_navigation_layout {
constexpr bottom_tab_layout::Layout strip{684, 1216, 4};
constexpr int top = strip.top();
constexpr int tab_at(int x, int y) { return strip.tab_at(x, y); }
}
