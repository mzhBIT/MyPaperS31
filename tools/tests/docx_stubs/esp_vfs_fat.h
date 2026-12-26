#pragma once
#include <cstdint>
#define ESP_OK 0
inline int esp_vfs_fat_info(const char *, uint64_t *total, uint64_t *available) {
    *total = uint64_t(1) << 30;
    *available = uint64_t(1) << 29;
    return ESP_OK;
}
