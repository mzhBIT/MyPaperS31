#include "ui/Clipboard.h"

#include "ui/Utf8Text.h"

namespace ui::clipboard {
namespace {
std::string value;
}

bool copy(const std::string &text)
{
    if (text.empty() || text.size() > max_bytes || !utf8::valid(text)) return false;
    for (unsigned char c : text) {
        if ((c < 32 && c != '\r' && c != '\n' && c != '\t') || c == 127) return false;
    }
    value = text;
    return true;
}

bool empty()
{
    return value.empty();
}

bool single_line()
{
    return value.find_first_of("\r\n\t") == std::string::npos;
}

void clear()
{
    std::string().swap(value);
}

bool paste_into(std::string &text, size_t &cursor, size_t limit, bool flatten)
{
    if (empty()) return false;
    if (single_line()) return utf8::insert(&text, &cursor, value, limit);
    if (!flatten) return false;
    // All current text editors display a single line. Keep a word boundary
    // when pasting a paragraph break or tab into those editors.
    std::string line;
    line.reserve(value.size());
    bool separator = false;
    for (char c : value) {
        if (c == '\r' || c == '\n' || c == '\t') {
            if (!separator) line.push_back(' ');
            separator = true;
        } else {
            line.push_back(c);
            separator = false;
        }
    }
    return utf8::insert(&text, &cursor, line, limit);
}

}  // namespace ui::clipboard
