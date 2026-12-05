#pragma once

#include <cstddef>
#include <string>

namespace ui::clipboard {

// Access from the Activity/UI thread. The clipboard lasts for the current boot.
constexpr size_t max_bytes = 4096;
bool copy(const std::string &text);
bool empty();
bool single_line();
void clear();
bool paste_into(std::string &text, size_t &cursor, size_t limit, bool flatten = true);

}  // namespace ui::clipboard
