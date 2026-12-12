#pragma once

#include <cstdint>
#include <string>

struct AmapConfig {
    std::string api_key;
    // West Lake, Hangzhou (Huxin Pavilion, Amap GCJ-02).
    double longitude = 120.144665;
    double latitude = 30.246381;
    uint8_t zoom = 12;
    bool offline = false;
    bool hybrid = false; // offline through Z16, online at display Z17..Z19.
    std::string offline_path;
    bool offline_viewport_saved = false;
};

bool amap_config_load(AmapConfig *config);
bool amap_config_save_api_key(const std::string &api_key);
bool amap_config_save_viewport(double longitude, double latitude, uint8_t zoom, bool offline = false, bool hybrid = false);
bool amap_config_save_source(uint8_t source); // 0 online, 1 offline, 2 hybrid.
bool amap_config_save_offline_path(const std::string &path);
