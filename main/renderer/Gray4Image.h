#pragma once

#include <M5GFX.h>
#include <lgfx/utility/lgfx_miniz.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gray4_image {
constexpr size_t header_size = 8;
constexpr int max_edge = 1400;

struct Size {
    int width = 0;
    int height = 0;

    size_t stride() const { return size_t(width + 1) / 2; }
    size_t bytes() const { return stride() * height; }
};

inline Size read_header(const uint8_t *data, size_t length, int max_width = max_edge,
                        int max_height = max_edge)
{
    if (!data || length < header_size || std::memcmp(data, "G4Z1", 4) != 0) return {};
    Size size{int(data[4]) * 256 + data[5], int(data[6]) * 256 + data[7]};
    if (!size.width || !size.height || size.width > max_width || size.height > max_height) return {};
    return size;
}

inline bool unpack(const uint8_t *data, size_t length, uint8_t *pixels, size_t expected)
{
    return length > header_size && expected &&
        lgfx_tinfl_decompress_mem_to_mem(pixels, expected, data + header_size,
                                       length - header_size, TINFL_FLAG_PARSE_ZLIB_HEADER) == expected;
}

inline bool draw(lgfx::LGFXBase &gfx, const uint8_t *pixels, Size src,
                 int x, int y, int width, int height)
{
    if (!src.width || !src.height || width < 1 || height < 1 ||
        width > max_edge || height > max_edge) return false;
    static const auto palette = [] {
        std::array<lgfx::rgb565_t, 16> colors{};
        for (int i = 0; i < 16; ++i) colors[i] = lgfx::color565(i * 17, i * 17, i * 17);
        return colors;
    }();
    constexpr auto depth = lgfx::color_depth_t::palette_4bit;
    if (width == src.width && height == src.height) {
        if ((width & 1) == 0) {
            gfx.pushImage(x, y, width, height, pixels, depth, palette.data());
        } else {
            for (int row = 0; row < height; ++row)
                gfx.pushImage(x, y + row, width, 1, pixels + row * src.stride(), depth, palette.data());
        }
        return true;
    }

    // Repack one row at a time. This keeps odd-width rows aligned and avoids
    // allocating a second full-size image when the reader fits a page.
    std::array<uint8_t, (max_edge + 1) / 2> packed_row;
    const auto x_step = (uint32_t(src.width) << 16) / width;
    const auto y_step = (uint32_t(src.height) << 16) / height;
    uint32_t source_y = 0;
    int previous_row = -1;
    for (int row = 0; row < height; ++row, source_y += y_step) {
        const int source_row = source_y >> 16;
        if (source_row != previous_row) {
            const auto *line = pixels + source_row * src.stride();
            uint32_t source_x = 0;
            for (int col = 0; col < width; ++col, source_x += x_step) {
                const unsigned source_col = source_x >> 16;
                const uint8_t gray = line[source_col / 2] >> ((source_col & 1) ? 0 : 4) & 0x0f;
                if (col & 1) packed_row[col / 2] = (packed_row[col / 2] & 0xf0) | gray;
                else packed_row[col / 2] = (gray << 4) | 0x0f;
            }
            previous_row = source_row;
        }
        gfx.pushImage(x, y + row, width, 1, packed_row.data(), depth, palette.data());
    }
    return true;
}
}  // namespace gray4_image
