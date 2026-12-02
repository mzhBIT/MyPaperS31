#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct RssCacheInfo {
    size_t files = 0;
    uint64_t bytes = 0;
};

// Reports and clears only RSS-owned temporary data. The subscription file and
// wallpapers explicitly saved by the user are intentionally excluded.
RssCacheInfo rss_cache_info();
bool clear_rss_cache(RssCacheInfo *removed = nullptr);

enum class RssImageMode : uint8_t { NasGray4, NasJpeg, Source };
struct RssOnlineConfig {
    std::string address;
    std::string key;
    RssImageMode image_mode = RssImageMode::NasGray4;
    bool ready() const;
};
constexpr size_t RSS_ONLINE_ADDRESS_LIMIT = 255;
constexpr size_t RSS_ONLINE_KEY_LENGTH = 64;
bool rss_valid_online_address(const std::string &address);
bool rss_valid_online_key(const std::string &key);
RssOnlineConfig load_rss_online_config();
bool save_rss_online_config(const RssOnlineConfig &config);
int rss_test_online(const RssOnlineConfig &config);

void launch_rss_online_settings();
void launch_rss_reader();
void launch_bing_wallpaper();

// Opens already-downloaded text in the same reflow reader used by RSS
// articles. The source URL is retained as a fallback/reference only.
void launch_rss_article(const std::string &title,
                        const std::string &text,
                        const std::string &source_url = {});
