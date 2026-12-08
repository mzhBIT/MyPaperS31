#include "parser/epub_html.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/RssReaderActivity.h"
#include "activities/ReaderBackgroundPickerActivity.h"
#include "activities/TextInputActivity.h"
#include "activities/ReaderOverlay.h"
#include "activities/ReaderTranslationActivity.h"
#include "deepseek/ReaderTranslation.h"
#include "ui/ReaderTextSelection.h"
#include "ui/ReaderAutoPage.h"
#include "ui/ReaderPageAnimation.h"
#include "activities/SettingActivity.h"
#include "reader_font.h"
#include "reader_style.h"
#include "renderer/DocumentLayout.h"
#include "renderer/TextRenderer.h"
#include "renderer/Gray4Image.h"
#include "renderer/TurboJpegDecoder.h"
#include "storage/app_paths.h"
#include "ui/SystemFont.h"
#include "ui/HeaderLayout.h"
#include "ui/AppStatusBar.h"
#include "ui/UiLocale.h"
#include "ui/reader_background.h"
#include "renderer/ReaderPageBuffer.h"
#include "ui/reader_book_cover.h"
#include "utils/CooperativeYield.h"
#include "wifi/wifi_setting.h"
#include "rss/RssHttpPolicy.h"
#include "rss/FeedStore.h"
#include "utils/Json.h"
#include "ui/Utf8Text.h"
#include "ui/ListFocus.h"

#include <M5Unified.h>
#include <esp_crt_bundle.h>
#include <esp_err.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_task.h>
#include <esp_wifi.h>
#include <esp_timer.h>
#include <lwip/netdb.h>
#include <lwip/inet.h>
#include <strings.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <sdkconfig.h>
#if CONFIG_IDF_TARGET_ESP32S31
#include "boards/MyPaperS31/AccelerometerS31.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static const char *TAG = "RSS";
static const char *RSS_CONFIG_PATH = "/sdcard/rss.txt";
static void log_feed_dns(const std::string& url)
{
#if CONFIG_LOG_MAXIMUM_LEVEL >= 3
    std::string origin, host;
    if (!rss_http::split_url(url, origin, host)) return;
    addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    const int64_t start = esp_timer_get_time();
    const int ret = getaddrinfo(host.c_str(), nullptr, &hints, &addresses);
    unsigned count = 0;
    for (auto* p = addresses; p && count < 4; p = p->ai_next) {
        if (p->ai_family != AF_INET) continue;
        char ip[INET_ADDRSTRLEN] = {};
        const auto* addr = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
        if (inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip)))
            ESP_LOGI(TAG, "feed DNS host=%s IPv4[%u]=%s", host.c_str(), count++, ip);
    }
    if (addresses) freeaddrinfo(addresses);
    ESP_LOGI(TAG, "feed DNS done host=%s ret=%d candidates=%u time=%lld ms",
             host.c_str(), ret, count, (esp_timer_get_time() - start) / 1000);
#else
    (void)url;
#endif
}
static const int TOP_H = app_status_bar::height;
static const int ARTICLE_TOP_H = app_status_bar::height;
static const int FEED_ROW_H = 78;
static const int NEWS_ROW_H = 150;
static constexpr int NEWS_TITLE_LINES = 2;
static constexpr int NEWS_ROW_TOP_PAD = 8;
static constexpr int NEWS_ROW_BOTTOM_PAD = 10;
static constexpr int NEWS_METADATA_GAP = 4;
static const int PAD = 12;
static const int MAX_FEED_BYTES = 256 * 1024;
static const int MAX_IMAGE_BYTES = 2 * 1024 * 1024;
static const int MAX_RSS_IMAGES_PER_ITEM = 32;
static constexpr int ARTICLE_FOOTER_H = 50;
static const char *WALLPAPER_SAVE_DIR = "/sdcard/images";
static constexpr const char *BING_RSS_URL = "https://rsshub.app/bing";

struct RssImageRef {
    std::string url;
    int width = 0;
    int height = 0;
};

using RssFeed = rss_feeds::Feed;

struct RssItem {
    std::string guid;
    std::string title;
    std::string link;
    std::string source;
    std::string date;
    std::string text;
    std::string body_html;
    std::vector<RssImageRef> images;
};

struct ArticleImage {
    std::string url;
    std::string source_url;
    std::string path;
    std::string ext;
    int width = 0;
    int height = 0;
    int layout_width = 0;
    int layout_height = 0;
    bool progressive = false;
};

static bool draw_gray4_article_image(lgfx::LGFXBase &gfx, const std::string &path,
                                     int x, int y, int width, int height)
{
    const int64_t start = esp_timer_get_time();
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
    if (!file || fseek(file.get(), 0, SEEK_END) != 0) return false;
    const long bytes = ftell(file.get());
    if (bytes <= long(gray4_image::header_size) || bytes > MAX_IMAGE_BYTES ||
        fseek(file.get(), 0, SEEK_SET) != 0) return false;
    constexpr unsigned psram = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    using Buffer = std::unique_ptr<uint8_t, decltype(&heap_caps_free)>;
    Buffer compressed(static_cast<uint8_t *>(heap_caps_malloc(bytes, psram)), heap_caps_free);
    if (!compressed || fread(compressed.get(), 1, bytes, file.get()) != size_t(bytes)) return false;
    file.reset();
    const auto size = gray4_image::read_header(compressed.get(), bytes);
    if (!size.bytes()) return false;
    const int64_t read_done = esp_timer_get_time();
    Buffer pixels(static_cast<uint8_t *>(heap_caps_malloc(size.bytes(), psram)), heap_caps_free);
    if (!pixels || !gray4_image::unpack(compressed.get(), bytes, pixels.get(), size.bytes())) return false;
    compressed.reset();
    const int64_t unpack_done = esp_timer_get_time();
    const bool ok = gray4_image::draw(gfx, pixels.get(), size, x, y, width, height);
    ESP_LOGI(TAG, "RSS gray4 draw bytes=%ld src=%dx%d dst=%dx%d read=%lld us inflate=%lld us draw=%lld us",
             bytes, size.width, size.height, width, height, (long long)(read_done - start),
             (long long)(unpack_done - read_done), (long long)(esp_timer_get_time() - unpack_done));
    return ok;
}

static bool draw_article_image_file(lgfx::LGFXBase &gfx, const ArticleImage &image,
                                    int x, int y, int width, int height, float scale)
{
    if (image.ext == ".gray4") return draw_gray4_article_image(gfx, image.path, x, y, width, height);
    if (image.ext == ".jpg") {
        bool ok = false;
        if (!image.progressive) {
            ok = gfx.drawJpgFile(image.path.c_str(), x, y, width, height,
                                 0, 0, scale, scale);
        }
        if (!ok) {
            turbo_jpeg::DrawStats stats;
            ok = turbo_jpeg::draw_file(gfx, image.path.c_str(), x, y,
                                       width, height, &stats);
            ESP_LOGI(TAG,
                     "RSS JPEG software draw path=%s progressive=%d size=%dx%d time=%lld ms ok=%d",
                     image.path.c_str(), image.progressive ? 1 : 0,
                     width, height, (long long)stats.total_ms, ok ? 1 : 0);
        }
        return ok;
    }
    if (image.ext == ".png") {
        return gfx.drawPngFile(image.path.c_str(), x, y, width, height,
                               0, 0, scale, scale);
    }
    if (image.ext == ".bmp") {
        return gfx.drawBmpFile(image.path.c_str(), x, y, width, height,
                               0, 0, scale, scale);
    }
    return false;
}

static std::vector<RssFeed> g_feeds;
static std::vector<RssItem> g_items;
static int g_focus = 0;
static int g_scroll = 0;
static int g_page = 0;
static std::vector<ArticleImage> g_article_images;
static document_layout::Pages g_article_pages;
static std::string g_status;
static RssItem g_external_article;

extern void launch_reader_font_picker(ReaderProfile profile);

bool rss_valid_online_address(const std::string &address)
{
    if (address.size() > RSS_ONLINE_ADDRESS_LIMIT || address.compare(0, 8, "https://") != 0)
        return false;
    std::string origin, host;
    if (!rss_http::split_url(address, origin, host) ||
        (address != origin && address != origin + "/")) return false;
    if (!std::all_of(host.begin(), host.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '.' || c == '-';
        })) return false;
    const auto separator = origin.find(':', 8);
    if (separator == std::string::npos) return true;
    const auto port = origin.substr(separator + 1);
    return !port.empty() && port.size() <= 5 &&
        std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c); }) &&
        std::atoi(port.c_str()) > 0 && std::atoi(port.c_str()) <= 65535;
}

bool rss_valid_online_key(const std::string &key)
{
    return key.size() == RSS_ONLINE_KEY_LENGTH &&
        rss_http::lowercase_hex(key, 0, RSS_ONLINE_KEY_LENGTH);
}

bool RssOnlineConfig::ready() const
{
    return rss_valid_online_address(address) && rss_valid_online_key(key);
}

RssOnlineConfig load_rss_online_config()
{
    RssOnlineConfig config;
    nvs_handle_t nvs;
    if (nvs_open("rss_reader", NVS_READONLY, &nvs) != ESP_OK) return config;
    char value[RSS_ONLINE_ADDRESS_LIMIT + RSS_ONLINE_KEY_LENGTH + 4] = {};
    size_t size = sizeof(value);
    uint8_t image_mode = 0;
    if (nvs_get_str(nvs, "online", value, &size) == ESP_OK) {
        std::string saved(value);
        const auto end = saved.find('\n', 2);
        if (saved.size() >= 3 && saved[1] == '\n' && end != std::string::npos) {
            image_mode = static_cast<uint8_t>(saved[0] - '0');
            config.address = saved.substr(2, end - 2);
            config.key = saved.substr(end + 1);
        }
    } else {
        nvs_get_u8(nvs, "image_mode", &image_mode);
    }
    nvs_close(nvs);
    if (image_mode <= uint8_t(RssImageMode::Source))
        config.image_mode = static_cast<RssImageMode>(image_mode);
    return config;
}

bool save_rss_online_config(const RssOnlineConfig &config)
{
    if ((!config.address.empty() && !rss_valid_online_address(config.address)) ||
        (!config.key.empty() && !rss_valid_online_key(config.key))) return false;
    std::string address = config.address;
    if (!address.empty() && address.back() == '/') address.pop_back();
    const std::string value = std::to_string(static_cast<unsigned>(config.image_mode)) +
        "\n" + address + "\n" + config.key;
    nvs_handle_t nvs;
    if (nvs_open("rss_reader", NVS_READWRITE, &nvs) != ESP_OK) return false;
    esp_err_t result = nvs_set_str(nvs, "online", value.c_str());
    if (result == ESP_OK) result = nvs_commit(nvs);
    nvs_close(nvs);
    return result == ESP_OK;
}

static int rss_online_request(const RssOnlineConfig &config, const char *route,
                              std::string &response, const std::string *feed_url = nullptr)
{
    if (!config.ready()) return 0;
    const bool had_network = wifi_setting_is_connected();
    if (!had_network && wifi_setting_connect_saved(CONFIG_WIFI_SETTING_CONNECT_TIMEOUT_MS) != ESP_OK)
        return 0;
    std::string url = config.address;
    if (url.back() == '/') url.pop_back();
    url += route;
    struct Payload {
        std::string &body;
        bool overflow = false;
    } payload{response};
    response.clear();
    esp_http_client_config_t http = {};
    http.url = url.c_str();
    http.addr_type = HTTP_ADDR_TYPE_INET;
    http.crt_bundle_attach = esp_crt_bundle_attach;
    http.disable_auto_redirect = true;
    http.timeout_ms = feed_url ? 35000 : 12000;
    http.user_data = &payload;
    http.event_handler = [](esp_http_client_event_t *event) -> esp_err_t {
        if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0) return ESP_OK;
        auto &state = *static_cast<Payload *>(event->user_data);
        const size_t size = static_cast<size_t>(event->data_len);
        if (size > 32768 - state.body.size()) state.overflow = true;
        if (!state.overflow) state.body.append(static_cast<const char *>(event->data), size);
        return ESP_OK;
    };
    esp_http_client_handle_t client = esp_http_client_init(&http);
    int status = 0;
    if (client) {
        const std::string credential = "Bearer " + config.key;
        esp_http_client_set_header(client, "Authorization", credential.c_str());
        esp_http_client_set_header(client, "Connection", "close");
        std::string request;
        if (feed_url) {
            request = "{\"url\":\"";
            for (char c : *feed_url) {
                if (c == '"' || c == '\\') request += '\\';
                request += c;
            }
            request += "\"}";
            esp_http_client_set_method(client, HTTP_METHOD_POST);
            esp_http_client_set_header(client, "Content-Type", "application/json");
            esp_http_client_set_post_field(client, request.c_str(), request.size());
        }
        const auto result = esp_http_client_perform(client);
        if (result == ESP_OK && !payload.overflow)
            status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
    }
    if (!had_network) wifi_setting_release();
    ESP_LOGI(TAG, "online request route=%s status=%d", route, status);
    return status;
}

static std::string rss_json_string(std::string_view object, const char *key)
{
    std::string_view encoded;
    std::string value;
    if (app_json::member(object, key, &encoded)) app_json::string(encoded, &value);
    return value;
}

struct RssOnlineSource {
    std::string id;
    std::string name;
};

static bool valid_rss_group_id(const std::string &id)
{
    return !id.empty() && id.size() <= 40 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

static void remember_online_source(std::vector<RssOnlineSource> &sources, std::string_view entry)
{
    auto id = rss_json_string(entry, "id");
    auto name = rss_feeds::trim(rss_json_string(entry, "name"));
    if (!valid_rss_group_id(id) || name.empty() || !ui::utf8::valid(name)) return;
    if (std::none_of(sources.begin(), sources.end(), [&](const auto &source) { return source.id == id; }))
        sources.push_back({std::move(id), std::move(name)});
}

static bool rss_catalog_feeds(const RssOnlineConfig &config, const std::string &body,
                              std::vector<RssFeed> *feeds, std::vector<RssOnlineSource> *sources = nullptr)
{
    auto path = rss_json_string(body, "feed_path");
    if (path.size() != 70 || path.compare(0, 5, "/rss/") != 0 ||
        !rss_http::lowercase_hex(path, 5, RSS_ONLINE_KEY_LENGTH) || path.back() != '/')
        return false;
    std::string_view categories;
    if (!app_json::member(body, "categories", &categories) ||
        categories.empty() || categories.front() != '[') return false;
    std::string_view upstream_sources;
    if (sources && app_json::member(body, "sources", &upstream_sources)) {
        app_json::ObjectIterator entries(upstream_sources);
        std::string_view entry;
        while (entries.next(&entry)) remember_online_source(*sources, entry);
    }
    if (!feeds) return true;
    std::string origin = config.address;
    if (origin.back() == '/') origin.pop_back();
    const std::string base = origin + path;
    feeds->push_back({ui_locale::text(ui_locale::TextId::RssAllItems), base + "all.xml"});
    app_json::ObjectIterator iterator(categories);
    std::string_view category;
    while (feeds->size() <= 32 && iterator.next(&category)) {
        const auto id = rss_json_string(category, "id");
        const auto name = rss_json_string(category, "name");
        if (!valid_rss_group_id(id) || name.empty() || name.size() > 120 || !ui::utf8::valid(name)) continue;
        static constexpr struct { const char *id; ui_locale::TextId title; } known[] = {
            {"technology", ui_locale::TextId::RssTechnology},
            {"finance", ui_locale::TextId::RssFinance},
            {"humanities", ui_locale::TextId::RssHumanities},
            {"history", ui_locale::TextId::RssHistory},
            {"politics", ui_locale::TextId::RssPolitics},
            {"current_affairs", ui_locale::TextId::RssCurrentAffairs},
        };
        const auto label = std::find_if(std::begin(known), std::end(known),
            [&](const auto &entry) { return id == entry.id; });
        feeds->push_back({label == std::end(known) ? name : ui_locale::text(label->title),
                          base + "category-" + id + ".xml"});
    }
    return true;
}

int rss_test_online(const RssOnlineConfig &config)
{
    std::string body;
    const int status = rss_online_request(config, "/v1/catalog", body);
    return status == 200 && !rss_catalog_feeds(config, body, nullptr) ? 422 : status;
}

RssCacheInfo rss_cache_info()
{
    RssCacheInfo info;
    DIR *dir = opendir(app_paths::rss_image_cache_dir());
    if (!dir) return info;

    while (dirent *entry = readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") == 0 ||
            std::strcmp(entry->d_name, "..") == 0) continue;
        std::string path = std::string(app_paths::rss_image_cache_dir()) + "/" + entry->d_name;
        struct stat st = {};
        if (stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) {
            ++info.files;
            if (st.st_size > 0) info.bytes += static_cast<uint64_t>(st.st_size);
        }
    }
    closedir(dir);
    return info;
}

bool clear_rss_cache(RssCacheInfo *removed)
{
    RssCacheInfo result;
    bool ok = true;
    DIR *dir = opendir(app_paths::rss_image_cache_dir());
    if (dir) {
        while (dirent *entry = readdir(dir)) {
            if (std::strcmp(entry->d_name, ".") == 0 ||
                std::strcmp(entry->d_name, "..") == 0) continue;
            std::string path = std::string(app_paths::rss_image_cache_dir()) + "/" + entry->d_name;
            struct stat st = {};
            if (stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) continue;
            if (unlink(path.c_str()) == 0) {
                ++result.files;
                if (st.st_size > 0) result.bytes += static_cast<uint64_t>(st.st_size);
            } else {
                ok = false;
                ESP_LOGW(TAG, "cache remove failed path=%s errno=%d", path.c_str(), errno);
            }
        }
        closedir(dir);
    } else if (errno != ENOENT) {
        ok = false;
        ESP_LOGW(TAG, "cache directory open failed path=%s errno=%d",
                 app_paths::rss_image_cache_dir(), errno);
    }

    // RSS feed/article payloads are intentionally memory-only. Release their
    // retained capacity as part of the same user-visible cache operation.
    std::vector<RssFeed>().swap(g_feeds);
    std::vector<RssItem>().swap(g_items);
    std::vector<ArticleImage>().swap(g_article_images);
    document_layout::Pages().swap(g_article_pages);
    std::string().swap(g_status);
    g_external_article = {};
    g_focus = 0;
    g_scroll = 0;
    g_page = 0;

    if (removed) *removed = result;
    ESP_LOGI(TAG, "cache cleared files=%u bytes=%llu ok=%d",
             static_cast<unsigned>(result.files),
             static_cast<unsigned long long>(result.bytes), ok ? 1 : 0);
    return ok;
}

static epd_mode_t reader_epd_mode()
{
    switch (reader_style_get(ReaderProfile::Rss).refresh_mode) {
    case 1:
        return epd_mode_t::epd_quality;
    case 2:
        return epd_mode_t::epd_text;
    case 3:
        return epd_mode_t::epd_fast;
    case 4:
        return epd_mode_t::epd_fastest;
    case 5:
        return epd_mode_t::epd_hd;
    default:
        return epd_mode_t::epd_fast;
    }
}

static std::string trim_copy(const std::string &s)
{
    size_t start = 0;
    while (start < s.size() && std::isspace((unsigned char)s[start])) start++;
    size_t end = s.size();
    while (end > start && std::isspace((unsigned char)s[end - 1])) end--;
    return s.substr(start, end - start);
}

static uint16_t be16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t hash32_string(const std::string &s)
{
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static std::string lower_copy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

static void log_tls_heap(const char *phase)
{
    const size_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t internal_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t dma_free = heap_caps_get_free_size(MALLOC_CAP_DMA);
    const size_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    const size_t spiram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG,
             "TLS heap %s: internal=%u largest=%u dma=%u dma_largest=%u spiram=%u",
             phase ? phase : "?",
             (unsigned)internal_free,
             (unsigned)internal_largest,
             (unsigned)dma_free,
             (unsigned)dma_largest,
             (unsigned)spiram_free);
}

struct HttpDocumentEndDetector {
    enum class Kind { Unknown, Xml, Json };

    Kind kind = Kind::Unknown;
    std::string xml_tail;
    int json_depth = 0;
    bool json_string = false;
    bool json_escape = false;

    bool consume(char c)
    {
        if (kind == Kind::Unknown && !std::isspace((unsigned char)c)) {
            if (c == '{' || c == '[') kind = Kind::Json;
            else if (c == '<') kind = Kind::Xml;
        }

        if (kind == Kind::Json) {
            if (json_string) {
                if (json_escape) json_escape = false;
                else if (c == '\\') json_escape = true;
                else if (c == '"') json_string = false;
                return false;
            }
            if (c == '"') {
                json_string = true;
            } else if (c == '{' || c == '[') {
                ++json_depth;
            } else if (c == '}' || c == ']') {
                if (json_depth > 0) --json_depth;
                return json_depth == 0;
            }
            return false;
        }

        if (kind == Kind::Xml) {
            char lower = (char)std::tolower((unsigned char)c);
            xml_tail.push_back(lower);
            if (xml_tail.size() > 12) xml_tail.erase(0, xml_tail.size() - 12);
            return (xml_tail.size() >= 6 && xml_tail.compare(xml_tail.size() - 6, 6, "</rss>") == 0) ||
                   (xml_tail.size() >= 7 && xml_tail.compare(xml_tail.size() - 7, 7, "</feed>") == 0) ||
                   (xml_tail.size() >= 10 && xml_tail.compare(xml_tail.size() - 10, 10, "</channel>") == 0) ||
                   (xml_tail.size() >= 10 && xml_tail.compare(xml_tail.size() - 10, 10, "</rdf:rdf>") == 0);
        }
        return false;
    }
};

static std::string image_ext_from_url(const std::string &url)
{
    size_t end = url.find_first_of("?#");
    std::string path = end == std::string::npos ? url : url.substr(0, end);
    size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) {
        std::string ext = lower_copy(path.substr(dot));
        if (ext == ".jpeg") return ".jpg";
        if (ext == ".jpg" || ext == ".png" || ext == ".bmp" || ext == ".gray4") return ext;
    }
    std::string lower = lower_copy(url.substr(0, url.find('#')));
    if (lower.find(".jpeg") != std::string::npos) return ".jpg";
    if (lower.find(".jpg") != std::string::npos) return ".jpg";
    if (lower.find(".png") != std::string::npos) return ".png";
    if (lower.find(".bmp") != std::string::npos) return ".bmp";
    return std::string();
}

static std::string cache_path_for_image_url(const std::string &url, const std::string &ext)
{
    char name[48];
    std::snprintf(name, sizeof(name), "/%08lx%s", (unsigned long)hash32_string(url), ext.c_str());
    return std::string(app_paths::rss_image_cache_dir()) + name;
}

static bool file_exists(const std::string &path)
{
    struct stat st = {};
    return stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
}

static bool probe_png_size(FILE *fp, int *w, int *h)
{
    uint8_t hdr[24];
    if (fseek(fp, 0, SEEK_SET) != 0) return false;
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) return false;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (memcmp(hdr, sig, sizeof(sig)) != 0 || memcmp(hdr + 12, "IHDR", 4) != 0) return false;
    *w = (int)(((uint32_t)hdr[16] << 24) | ((uint32_t)hdr[17] << 16) | ((uint32_t)hdr[18] << 8) | hdr[19]);
    *h = (int)(((uint32_t)hdr[20] << 24) | ((uint32_t)hdr[21] << 16) | ((uint32_t)hdr[22] << 8) | hdr[23]);
    return *w > 0 && *h > 0;
}

static bool probe_bmp_size(FILE *fp, int *w, int *h)
{
    uint8_t hdr[26];
    if (fseek(fp, 0, SEEK_SET) != 0) return false;
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) return false;
    if (hdr[0] != 'B' || hdr[1] != 'M') return false;
    int32_t bw = (int32_t)le32(hdr + 18);
    int32_t bh = (int32_t)le32(hdr + 22);
    if (bw == 0 || bh == 0) return false;
    *w = bw < 0 ? -bw : bw;
    *h = bh < 0 ? -bh : bh;
    return *w > 0 && *h > 0;
}

static bool probe_jpeg_size(FILE *fp, int *w, int *h, bool *progressive)
{
    if (progressive) *progressive = false;
    if (fseek(fp, 0, SEEK_SET) != 0) return false;
    int a = fgetc(fp);
    int b = fgetc(fp);
    if (a != 0xFF || b != 0xD8) return false;

    while (true) {
        int c = fgetc(fp);
        while (c == 0xFF) c = fgetc(fp);
        if (c == EOF || c == 0xD9 || c == 0xDA) return false;
        uint8_t lenbuf[2];
        if (fread(lenbuf, 1, 2, fp) != 2) return false;
        int len = be16(lenbuf);
        if (len < 2) return false;
        bool sof = (c >= 0xC0 && c <= 0xC3) || (c >= 0xC5 && c <= 0xC7) ||
                   (c >= 0xC9 && c <= 0xCB) || (c >= 0xCD && c <= 0xCF);
        if (sof) {
            if (progressive) *progressive = c == 0xC2 || c == 0xC6 || c == 0xCA || c == 0xCE;
            uint8_t dim[5];
            if (fread(dim, 1, sizeof(dim), fp) != sizeof(dim)) return false;
            *h = be16(dim + 1);
            *w = be16(dim + 3);
            return *w > 0 && *h > 0;
        }
        if (fseek(fp, len - 2, SEEK_CUR) != 0) return false;
    }
}

static bool probe_image_size(const std::string &path, const std::string &ext, int *w, int *h, bool *jpg_progressive)
{
    if (w) *w = 0;
    if (h) *h = 0;
    if (jpg_progressive) *jpg_progressive = false;
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp) return false;
    bool ok = false;
    if (ext == ".gray4") {
        uint8_t header[gray4_image::header_size];
        if (fread(header, 1, sizeof(header), fp) == sizeof(header) && fgetc(fp) != EOF) {
            const auto size = gray4_image::read_header(header, sizeof(header));
            *w = size.width;
            *h = size.height;
            ok = size.bytes() != 0;
        }
    } else if (ext == ".jpg") ok = probe_jpeg_size(fp, w, h, jpg_progressive);
    else if (ext == ".png") ok = probe_png_size(fp, w, h);
    else if (ext == ".bmp") ok = probe_bmp_size(fp, w, h);
    fclose(fp);
    return ok;
}

static std::string xml_unescape(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    size_t next_yield_check = 256 * 1024;
    CooperativeYield cooperative_yield;
    for (size_t i = 0; i < s.size();) {
        if (i >= next_yield_check) {
            cooperative_yield.ifDue();
            next_yield_check = i + 256 * 1024;
        }
        if (s[i] == '&') {
            // Search only inside the maximum supported entity length. The old
            // unbounded find(';') made input containing many bare '&' bytes
            // quadratic and could starve IDLE0 long enough to trip the WDT.
            size_t semi = i + 1;
            size_t limit = std::min(s.size(), i + 13);
            while (semi < limit && s[semi] != ';' && s[semi] != '&' &&
                   !std::isspace((unsigned char)s[semi])) {
                ++semi;
            }
            if (semi < limit && s[semi] == ';') {
                size_t start = i + 1;
                size_t len = semi - start;
                char decoded = 0;
                if (len == 3 && s.compare(start, len, "amp") == 0) decoded = '&';
                else if (len == 2 && s.compare(start, len, "lt") == 0) decoded = '<';
                else if (len == 2 && s.compare(start, len, "gt") == 0) decoded = '>';
                else if (len == 4 && s.compare(start, len, "quot") == 0) decoded = '"';
                else if (len == 4 && s.compare(start, len, "apos") == 0) decoded = '\'';
                else if (len == 4 && s.compare(start, len, "nbsp") == 0) decoded = ' ';
                if (decoded != 0) {
                    out.push_back(decoded);
                    i = semi + 1;
                    continue;
                }
            }
        }
        out.push_back(s[i++]);
    }
    return out;
}

static std::string strip_cdata(const std::string &s)
{
    const char *a = "<![CDATA[";
    const char *b = "]]>";
    if (s.rfind(a, 0) == 0 && s.size() >= std::strlen(a) + std::strlen(b) &&
        s.compare(s.size() - std::strlen(b), std::strlen(b), b) == 0) {
        return s.substr(std::strlen(a), s.size() - std::strlen(a) - std::strlen(b));
    }
    return s;
}

static std::string strip_html(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    bool in_tag = false;
    size_t next_yield_check = 256 * 1024;
    CooperativeYield cooperative_yield;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i >= next_yield_check) {
            cooperative_yield.ifDue();
            next_yield_check = i + 256 * 1024;
        }
        char c = s[i];
        if (c == '<') {
            in_tag = true;
            if (i + 3 < s.size()) {
                char a = (char)std::tolower((unsigned char)s[i + 1]);
                char b = (char)std::tolower((unsigned char)s[i + 2]);
                if (a == 'p') out += "\n\n";
                else if (a == 'b' && b == 'r') out.push_back('\n');
            }
            continue;
        }
        if (c == '>') {
            in_tag = false;
            continue;
        }
        if (!in_tag) out.push_back(c);
    }
    return xml_unescape(out);
}

static bool should_keep_ascii_space_between(char prev, char next)
{
    unsigned char p = (unsigned char)prev;
    unsigned char n = (unsigned char)next;
    if (p >= 0x80 || n >= 0x80) return false;
    if (std::ispunct(n) && n != '(' && n != '[' && n != '{') return false;
    return std::isalnum(p) || std::isalnum(n);
}

static bool should_keep_cjk_gap_between(char prev, char next)
{
    unsigned char p = (unsigned char)prev;
    unsigned char n = (unsigned char)next;
    if (p < 0x80 && std::ispunct(p)) return false;
    if (n < 0x80 && std::ispunct(n) && n != '(' && n != '[' && n != '{') return false;
    return p >= 0x80 || n >= 0x80;
}

static std::string normalize_article_text(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    size_t next_yield_check = 256 * 1024;
    CooperativeYield cooperative_yield;
    for (size_t i = 0; i < s.size();) {
        if (i >= next_yield_check) {
            cooperative_yield.ifDue();
            next_yield_check = i + 256 * 1024;
        }
        unsigned char c = (unsigned char)s[i];
        if (std::isspace(c)) {
            int newlines = 0;
            bool had_plain_space = false;
            while (i < s.size() && std::isspace((unsigned char)s[i])) {
                if (s[i] == '\n' || s[i] == '\r') newlines++;
                else if (s[i] == ' ' || s[i] == '\t') had_plain_space = true;
                i++;
            }

            while (!out.empty() && out.back() == ' ') out.pop_back();
            if (newlines >= 2) {
                while (!out.empty() && out.back() == '\n') out.pop_back();
                if (!out.empty()) out += "\n\n";
            } else if (newlines == 0 && had_plain_space && !out.empty() && i < s.size() &&
                       out.back() != '\n' && should_keep_cjk_gap_between(out.back(), s[i])) {
                out += "\xE3\x80\x80";
            } else if (!out.empty() && i < s.size() && out.back() != '\n' &&
                       should_keep_ascii_space_between(out.back(), s[i])) {
                out.push_back(' ');
            }
            continue;
        }
        out.push_back(s[i++]);
    }
    return trim_copy(out);
}

static bool is_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

static int days_in_month(int year, int month)
{
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2) return is_leap_year(year) ? 29 : 28;
    if (month < 1 || month > 12) return 30;
    return days[month - 1];
}

static int month_from_name(const char *name)
{
    static const char *months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };
    for (int i = 0; i < 12; ++i) {
        if (std::tolower((unsigned char)name[0]) == std::tolower((unsigned char)months[i][0]) &&
            std::tolower((unsigned char)name[1]) == std::tolower((unsigned char)months[i][1]) &&
            std::tolower((unsigned char)name[2]) == std::tolower((unsigned char)months[i][2])) {
            return i + 1;
        }
    }
    return 0;
}

static void add_minutes(int *year, int *month, int *day, int *hour, int *minute, int delta)
{
    if (!year || !month || !day || !hour || !minute) return;
    int total = *hour * 60 + *minute + delta;
    while (total < 0) {
        total += 24 * 60;
        (*day)--;
        if (*day < 1) {
            (*month)--;
            if (*month < 1) {
                *month = 12;
                (*year)--;
            }
            *day = days_in_month(*year, *month);
        }
    }
    while (total >= 24 * 60) {
        total -= 24 * 60;
        (*day)++;
        int dim = days_in_month(*year, *month);
        if (*day > dim) {
            *day = 1;
            (*month)++;
            if (*month > 12) {
                *month = 1;
                (*year)++;
            }
        }
    }
    *hour = total / 60;
    *minute = total % 60;
}

static int parse_timezone_offset_minutes(const std::string &tz)
{
    if (tz == "GMT" || tz == "UTC" || tz == "UT" || tz == "Z") return 0;
    if (tz.size() == 5 && (tz[0] == '+' || tz[0] == '-') &&
        std::isdigit((unsigned char)tz[1]) && std::isdigit((unsigned char)tz[2]) &&
        std::isdigit((unsigned char)tz[3]) && std::isdigit((unsigned char)tz[4])) {
        int hh = (tz[1] - '0') * 10 + (tz[2] - '0');
        int mm = (tz[3] - '0') * 10 + (tz[4] - '0');
        int sign = tz[0] == '-' ? -1 : 1;
        return sign * (hh * 60 + mm);
    }
    return 0;
}

static std::string beijing_date(const std::string &date)
{
    if (date.empty()) return date;

    int day = 0, year = 0, hour = 0, minute = 0, second = 0;
    char mon_name[8] = {};
    char tz[16] = {};
    int matched = std::sscanf(date.c_str(), "%*[^,], %d %7s %d %d:%d:%d %15s",
                              &day, mon_name, &year, &hour, &minute, &second, tz);
    if (matched < 6) {
        matched = std::sscanf(date.c_str(), "%d %7s %d %d:%d:%d %15s",
                              &day, mon_name, &year, &hour, &minute, &second, tz);
    }
    int month = month_from_name(mon_name);
    if (matched < 6 || month == 0) return date;
    if (matched < 7) std::snprintf(tz, sizeof(tz), "GMT");

    int source_offset = parse_timezone_offset_minutes(tz);
    add_minutes(&year, &month, &day, &hour, &minute, 8 * 60 - source_offset);

    char out[32];
    std::snprintf(out, sizeof(out), "%04d-%02d-%02d %02d:%02d", year, month, day, hour, minute);
    return out;
}

static bool tag_name_match(const std::string &xml, size_t lt, const char *tag)
{
    size_t i = lt + 1;
    if (i < xml.size() && xml[i] == '/') i++;
    const char *p = tag;
    while (*p && i < xml.size()) {
        if (std::tolower((unsigned char)xml[i]) != std::tolower((unsigned char)*p)) return false;
        i++;
        p++;
    }
    if (*p) return false;
    return i < xml.size() && (xml[i] == '>' || xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n');
}

static std::string extract_tag(const std::string &xml, const char *tag, bool html_body = false)
{
    std::string close = std::string("</") + tag + ">";
    for (size_t lt = xml.find('<'); lt != std::string::npos; lt = xml.find('<', lt + 1)) {
        if (!tag_name_match(xml, lt, tag)) continue;
        size_t gt = xml.find('>', lt);
        if (gt == std::string::npos) return std::string();
        size_t start = gt + 1;
        while (start < xml.size() && std::isspace(static_cast<unsigned char>(xml[start]))) ++start;
        if (html_body && xml.compare(start, 9, "<![CDATA[") == 0) {
            const size_t end = xml.find("]]>", start + 9);
            if (end != std::string::npos) return trim_copy(xml.substr(start + 9, end - start - 9));
        }
        const size_t end = xml.find(close, start);
        if (end == std::string::npos) return std::string();
        return trim_copy(xml_unescape(strip_cdata(xml.substr(start, end - start))));
    }
    return std::string();
}

static std::string extract_any_tag(const std::string &xml, const char *a, const char *b,
                                   bool html_body = false)
{
    std::string v = extract_tag(xml, a, html_body);
    return v.empty() ? extract_tag(xml, b, html_body) : v;
}

static std::string attr_value(const std::string &tag, const char *attr)
{
    std::string lower = lower_copy(tag);
    std::string key = lower_copy(attr);
    size_t p = lower.find(key);
    while (p != std::string::npos) {
        bool boundary_before = p == 0 || std::isspace((unsigned char)lower[p - 1]) || lower[p - 1] == '<';
        size_t after = p + key.size();
        if (boundary_before && after < lower.size()) {
            while (after < lower.size() && std::isspace((unsigned char)lower[after])) after++;
            if (after < lower.size() && lower[after] == '=') {
                after++;
                while (after < tag.size() && std::isspace((unsigned char)tag[after])) after++;
                if (after < tag.size() && (tag[after] == '"' || tag[after] == '\'')) {
                    char quote = tag[after++];
                    size_t end = tag.find(quote, after);
                    if (end != std::string::npos) return xml_unescape(tag.substr(after, end - after));
                }
            }
        }
        p = lower.find(key, p + 1);
    }
    return std::string();
}

static std::string first_tag_attr_value(const std::string &xml, const char *tag_name, const char *attr)
{
    for (size_t lt = xml.find('<'); lt != std::string::npos; lt = xml.find('<', lt + 1)) {
        if (!tag_name_match(xml, lt, tag_name)) continue;
        size_t gt = xml.find('>', lt);
        if (gt == std::string::npos) return std::string();
        std::string v = attr_value(xml.substr(lt, gt - lt + 1), attr);
        if (!v.empty()) return v;
    }
    return std::string();
}

static std::string normalize_image_url(const std::string &url)
{
    std::string u = trim_copy(url);
    if (u.rfind("//", 0) == 0) return "https:" + u;
    if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) return u;
    return std::string();
}

static void add_image_ref(std::vector<RssImageRef> &refs, const std::string &url,
                          int width = 0, int height = 0)
{
    auto normalized = normalize_image_url(url);
    if (normalized.empty() || image_ext_from_url(normalized).empty()) return;
    for (auto &ref : refs) {
        if (ref.url != normalized) continue;
        if (ref.width <= 0) ref.width = width;
        if (ref.height <= 0) ref.height = height;
        return;
    }
    if (refs.size() < MAX_RSS_IMAGES_PER_ITEM)
        refs.push_back({std::move(normalized), width, height});
}

static bool has_html_tags(std::string_view text)
{
    for (size_t lt = text.find('<'); lt != std::string_view::npos; lt = text.find('<', lt + 1)) {
        size_t start = lt + 1;
        if (start < text.size() && text[start] == '/') ++start;
        if (start == text.size() || !std::isalpha(static_cast<unsigned char>(text[start]))) continue;
        const size_t end = text.find_first_of("<>", start);
        if (end != std::string_view::npos && text[end] == '>') return true;
    }
    return false;
}

static bool parse_rss_items(const std::string &xml, std::vector<RssItem> *items)
{
    if (!items) return false;
    int64_t t0 = esp_timer_get_time();
    items->clear();
    size_t pos = 0;
    CooperativeYield cooperative_yield;
    while (items->size() < 40) {
        size_t start = xml.find("<item", pos);
        if (start == std::string::npos) break;
        size_t start_gt = xml.find('>', start);
        size_t end = xml.find("</item>", start_gt == std::string::npos ? start : start_gt);
        if (start_gt == std::string::npos || end == std::string::npos) break;
        std::string item_xml = xml.substr(start_gt + 1, end - start_gt - 1);
        RssItem item;
        item.guid = extract_tag(item_xml, "guid");
        std::string content = extract_any_tag(item_xml, "content:encoded", "description", true);
        if (has_html_tags(content)) item.body_html = std::move(content);
        else item.text = xml_unescape(content);
        item.title = strip_html(extract_tag(item_xml, "title"));
        item.link = strip_html(extract_tag(item_xml, "link"));
        item.source = strip_html(extract_tag(item_xml, "source"));
        item.date = strip_html(extract_any_tag(item_xml, "pubDate", "updated"));
        add_image_ref(item.images, first_tag_attr_value(item_xml, "media:content", "url"));
        add_image_ref(item.images, first_tag_attr_value(item_xml, "media:thumbnail", "url"));
        add_image_ref(item.images, first_tag_attr_value(item_xml, "enclosure", "url"));
        if (!item.title.empty()) items->push_back(std::move(item));
        pos = end + 7;
        cooperative_yield.ifDue();
    }
    ESP_LOGI(TAG, "parse feed bytes=%u items=%u time=%lld ms",
             (unsigned)xml.size(),
             (unsigned)items->size(),
             (esp_timer_get_time() - t0) / 1000);
    return !items->empty();
}

static std::string json_string_value(const std::string &obj, const char *key)
{
    std::string needle = std::string("\"") + key + "\"";
    size_t p = obj.find(needle);
    if (p == std::string::npos) return std::string();
    p = obj.find(':', p + needle.size());
    if (p == std::string::npos) return std::string();
    p = obj.find('"', p + 1);
    if (p == std::string::npos) return std::string();
    std::string out;
    for (++p; p < obj.size(); ++p) {
        char c = obj[p];
        if (c == '"') break;
        if (c == '\\' && p + 1 < obj.size()) {
            char e = obj[++p];
            if (e == 'n') out.push_back('\n');
            else if (e == 'r') out.push_back('\r');
            else if (e == 't') out.push_back('\t');
            else out.push_back(e);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

static int json_hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void append_utf8_codepoint(std::string *out, uint32_t cp)
{
    if (!out) return;
    if (cp < 0x80) {
        out->push_back((char)cp);
    } else if (cp < 0x800) {
        out->push_back((char)(0xC0 | (cp >> 6)));
        out->push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out->push_back((char)(0xE0 | (cp >> 12)));
        out->push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out->push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out->push_back((char)(0xF0 | (cp >> 18)));
        out->push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out->push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out->push_back((char)(0x80 | (cp & 0x3F)));
    }
}

static bool parse_json_u16(const std::string &s, size_t pos, uint32_t *out)
{
    if (!out || pos + 4 > s.size()) return false;
    uint32_t cp = 0;
    for (int i = 0; i < 4; ++i) {
        int v = json_hex_value(s[pos + i]);
        if (v < 0) return false;
        cp = (cp << 4) | (uint32_t)v;
    }
    *out = cp;
    return true;
}

static std::string json_string_value_utf8(const std::string &obj, const char *key)
{
    std::string needle = std::string("\"") + key + "\"";
    size_t p = obj.find(needle);
    if (p == std::string::npos) return std::string();
    p = obj.find(':', p + needle.size());
    if (p == std::string::npos) return std::string();
    p = obj.find_first_not_of(" \t\r\n", p + 1);
    if (p == std::string::npos || obj[p] != '"') return std::string();
    std::string out;
    for (++p; p < obj.size(); ++p) {
        char c = obj[p];
        if (c == '"') break;
        if (c == '\\' && p + 1 < obj.size()) {
            char e = obj[++p];
            if (e == 'n') out.push_back('\n');
            else if (e == 'r') out.push_back('\r');
            else if (e == 't') out.push_back('\t');
            else if (e == 'b') out.push_back('\b');
            else if (e == 'f') out.push_back('\f');
            else if (e == 'u') {
                uint32_t cp = 0;
                if (parse_json_u16(obj, p + 1, &cp)) {
                    p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p + 6 < obj.size() &&
                        obj[p + 1] == '\\' && obj[p + 2] == 'u') {
                        uint32_t lo = 0;
                        if (parse_json_u16(obj, p + 3, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            p += 6;
                        }
                    }
                    append_utf8_codepoint(&out, cp);
                }
            } else {
                out.push_back(e);
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

static std::string bing_date_text(const std::string &startdate)
{
    if (startdate.size() != 8) return startdate;
    return startdate.substr(0, 4) + "-" + startdate.substr(4, 2) + "-" + startdate.substr(6, 2) + " 00:00";
}

static std::string bing_image_url_from_fields(const std::string &url, const std::string &urlbase)
{
    std::string image_url;
    if (!urlbase.empty()) {
        image_url = urlbase + "_1280x720.jpg";
    } else {
        image_url = url;
        size_t query_extra = image_url.find('&');
        if (query_extra != std::string::npos) image_url.erase(query_extra);
    }
    if (image_url.empty()) return std::string();
    return image_url.rfind("http", 0) == 0 ? image_url : ("https://www.bing.com" + image_url);
}

static bool parse_bing_wallpaper_items(const std::string &json, std::vector<RssItem> *items)
{
    if (!items) return false;
    items->clear();
    size_t arr = json.find("\"images\"");
    if (arr == std::string::npos) return false;
    size_t pos = json.find('{', arr);
    while (pos != std::string::npos && items->size() < 16) {
        int depth = 0;
        bool in_str = false;
        bool esc = false;
        size_t end = pos;
        for (; end < json.size(); ++end) {
            char c = json[end];
            if (esc) {
                esc = false;
                continue;
            }
            if (c == '\\' && in_str) {
                esc = true;
                continue;
            }
            if (c == '"') in_str = !in_str;
            if (in_str) continue;
            if (c == '{') depth++;
            else if (c == '}') {
                depth--;
                if (depth == 0) break;
            }
        }
        if (end >= json.size()) break;

        std::string obj = json.substr(pos, end - pos + 1);
        std::string url = json_string_value_utf8(obj, "url");
        std::string urlbase = json_string_value_utf8(obj, "urlbase");
        std::string full_url = bing_image_url_from_fields(url, urlbase);
        std::string title = json_string_value_utf8(obj, "title");
        std::string copyright = json_string_value_utf8(obj, "copyright");
        std::string date = json_string_value_utf8(obj, "startdate");
        if (!full_url.empty()) {
            RssItem item;
            item.title = title.empty() ? ui_locale::text(ui_locale::TextId::BingWallpaper) : title;
            item.date = bing_date_text(date);
            item.text = trim_copy(json_string_value_utf8(obj, "description"));
            if (item.text.empty()) item.text = copyright.empty() ? item.title : copyright;
            item.link = json_string_value_utf8(obj, "copyrightlink");
            item.images.push_back({std::move(full_url), 1280, 720});
            items->push_back(item);
        }
        pos = json.find('{', end + 1);
    }
    return !items->empty();
}

static void load_feeds(std::vector<RssFeed> &legacy_nas_feeds)
{
    g_feeds.clear();
    const auto loaded=rss_feeds::load(RSS_CONFIG_PATH,g_feeds);
    if (loaded==rss_feeds::Load::Error) {
        g_status=ui_locale::text(ui_locale::TextId::FeedLoadFailed);
        return;
    }
    if (loaded==rss_feeds::Load::Missing) {
        g_feeds.push_back({ui_locale::text(ui_locale::TextId::FeedItHome), "https://www.ithome.com/rss"});
        g_feeds.push_back({ui_locale::text(ui_locale::TextId::FeedZaobaoChina), "https://plink.anyfeeder.com/zaobao/realtime/china"});
        g_feeds.push_back({ui_locale::text(ui_locale::TextId::FeedZaobaoWorld), "https://plink.anyfeeder.com/zaobao/realtime/world"});
        g_feeds.push_back({ui_locale::text(ui_locale::TextId::FeedThePaper), "https://plink.anyfeeder.com/thepaper"});
        g_feeds.push_back({ui_locale::text(ui_locale::TextId::FeedFortuneChina), "https://plink.anyfeeder.com/fortunechina"});
        g_feeds.push_back({ui_locale::text(ui_locale::TextId::FeedWallstreetcn), "https://feed.wallstreetcn.com/wallstreetcn/news/global"});
    } else {
        // Preserve previously configured NAS URLs in the subscription file.
        g_feeds.erase(std::remove_if(g_feeds.begin(), g_feeds.end(), [&](const RssFeed &feed) {
            if (rss_http::mypaper_keyed_url(feed.url)) {
                legacy_nas_feeds.push_back(feed);
                return true;
            }
            return feed.url == BING_RSS_URL;
        }), g_feeds.end());
    }
}

class RssReaderActivity : public Activity {
public:
    enum class Entry { Feeds, ExternalArticle, BingWallpaper };

    explicit RssReaderActivity(Entry entry = Entry::Feeds) : _entry(entry) {}

    ~RssReaderActivity() override
    {
        stop_article_image_loader();
#if CONFIG_IDF_TARGET_ESP32S31
        if (bing_wallpaper_mode()) leave_wallpaper_view();
#endif
        if (!bing_wallpaper_mode()) reader_text_renderer().releaseFontStreamCache();
        if (_image_result_queue) {
            vQueueDelete(_image_result_queue);
            _image_result_queue = nullptr;
        }
        release_network();
    }

    void on_create() override
    {
#if CONFIG_IDF_TARGET_ESP32S31
        if (bing_wallpaper_mode()) _wallpaper_base_rotation = M5.Display.getRotation();
#endif
        if (!bing_wallpaper_mode()) {
            _reader_overlay.set_profile(ReaderProfile::Rss);
            // Snapshot all preferences together on the first RSS visit.
            reader_style_get(ReaderProfile::Rss);
            reader_font_path(ReaderProfile::Rss);
            reader_background_enabled(ReaderProfile::Rss);
            reader_book_cover_enabled(ReaderProfile::Rss);
            _reader_overlay.set_chapters_enabled(false);
        }
        _image_result_queue = xQueueCreate(1, sizeof(ArticleImageLoadResult *));
        if (_entry == Entry::ExternalArticle) {
            g_items.clear();
            g_items.push_back(g_external_article);
            g_focus = 0;
            g_scroll = 0;
            _view = View::Items;
            open_item();
            return;
        }
        g_status.clear(); // Do not retain an old connection error after changing uplinks.
        if (bing_wallpaper_mode()) _view = View::Items;
        else load_feeds(_legacy_nas_feeds);
        if (!wifi_setting_is_connected())
            draw_status(bing_wallpaper_mode() ? status_title() : "RSS", network_hint(false));
        // Do not start a Wi-Fi/RNDIS handshake while the EPD high-voltage rails
        // are powering up.  On the cellular module this overlap can produce a
        // supply-current peak large enough to reboot it into the 2ECC:3004 ROM
        // boot port before it returns as the normal 2ECC:3012 device.
        M5.Display.waitDisplay();
        _network_ok = connect_network();
        if (!_network_ok) g_status = network_hint(true);
        if (bing_wallpaper_mode()) load_items(BING_RSS_URL);
        else draw_feeds();
    }

    void on_show() override
    {
        _auto_page.reset();
        if (_pending_feed_url || !_pending_online_url.empty()) return;
        if (!_seen_show) {
            _seen_show = true;
            return;
        }
        if (_view == View::Article) {
            if (!bing_wallpaper_mode()) {
                rebuild_article_lines(false);
                _reader_overlay.clear_settings_dirty();
            }
            draw_article();
        } else if (_view == View::Feeds && _online && !_news_load &&
                   _online_feeds.empty() && load_rss_online_config().ready()) {
            start_online_load(NewsLoadKind::Catalog);
        } else {
            redraw_list();
        }
    }

    void loop() override
    {
        if (_pending_feed_url) {
            _pending_feed_url=false;
            edit_feed(FeedEdit::AddUrl);
            return;
        }
        if (!_pending_online_url.empty()) {
            auto url = std::move(_pending_online_url);
            _pending_online_url.clear();
            start_online_load(NewsLoadKind::AddSource, std::move(url));
            return;
        }
        poll_news_load();
        if (poll_article_image_loader()) return;
#if CONFIG_IDF_TARGET_ESP32S31
        if (poll_wallpaper_orientation()) return;
#endif
        if (_selection.active()) { _selection.poll(); return; }
        if (_source_list_pending && !_news_load && !_source_menu_open && show_source_filter())
            start_news_load(NewsLoadKind::Open);
        if (_article_images_need_redraw && _view == View::Article &&
            !_reader_overlay.visible() && !M5.Display.displayBusy()) draw_article();
        if (!bing_wallpaper_mode()) {
            run_article_prefetch();
            const bool allowed = _view == View::Article && !_reader_overlay.visible() &&
                !M5.Display.displayBusy() && !page_has_pending_images(g_page) &&
                g_page + 1 < article_page_count() &&
                (_article_frame_origin != g_page || !_article_frame.buffer || _article_frame.ready);
            if (_auto_page.due(esp_timer_get_time(), reader_auto_page_seconds(ReaderProfile::Rss), allowed)) {
                next_article_page();
            }
        }
        if (_view == View::Article && !_reader_overlay.visible() && !M5.Display.displayBusy())
            start_article_image_loader();
        if ((_view != View::Article || article_header_visible() || _reader_overlay.visible()) &&
            !_confirm_wallpaper_save && _feed_menu==FeedMenu::None && !_news_load) {
            if (_view == View::Items && _news_error_until &&
                esp_timer_get_time() >= _news_error_until && !M5.Display.displayBusy()) {
                _news_error_until = 0;
                draw_news_header();
            } else {
                _status_bar.refresh(status_title());
            }
        }
    }

    bool can_standby() const override { return !_image_load_busy && !_news_load; }
    const char *standby_book_cover_path() const override {
        return _view == View::Article && !bing_wallpaper_mode()
            ? reader_book_cover_path(ReaderProfile::Rss) : nullptr;
    }
    void on_hide() override
    {
        _selection.dismiss();
#if CONFIG_IDF_TARGET_ESP32S31
        if (bing_wallpaper_mode()) leave_wallpaper_view();
#endif
    }

    void on_standby_enter() override
    {
        _selection.dismiss();
        _auto_page.reset();
#if CONFIG_IDF_TARGET_ESP32S31
        // Keep the display orientation for the standby framebuffer snapshot.
        if (bing_wallpaper_mode()) stop_wallpaper_motion();
#endif
    }
    void on_standby_resume() override { _auto_page.reset(); }
    bool on_navigation_key(int direction) override { return on_key(direction < 0 ? APP_KEY_UP : APP_KEY_DOWN); }
    bool on_cover_home_key() override { return _view == View::Article && on_key(APP_KEY_BACK); }
    bool on_reader_menu_key() override {
        if (_view != View::Article || bing_wallpaper_mode()) return false;
        return on_key(_reader_overlay.visible() ? APP_KEY_BACK : APP_KEY_EXTRA);
    }
    bool on_ai_key() override {
        if (_entry != Entry::Feeds || _view != View::Article || _reader_overlay.visible()) return false;
        translate_article();
        return true;
    }
    bool on_key(int key) override
    {
        _auto_page.reset();
        if (_selection.handle_key(key)) return true;
        if (_feed_menu!=FeedMenu::None) return feed_menu_key(key);
        if (_source_menu_open) return source_menu_key(key);
        if (show_source_filter() && key == APP_KEY_EXTRA) {
            open_source_menu();
            return true;
        }
        if (_view == View::Feeds && key == APP_KEY_EXTRA) { add_feed(); return true; }
        if (_view == View::Article) return article_key(key);
        if (key == APP_KEY_BACK) {
            if (_view == View::Items && !bing_wallpaper_mode()) {
                _discard_news_load = bool(_news_load);
                _source_list_pending = false;
                _all_items = {};
                _view = View::Feeds;
                g_focus = _feed_focus;
                g_scroll = _feed_scroll;
                redraw_list();
                return true;
            }
            if (_image_load_busy) {
                _cancel_image_load = true;
                _exit_when_image_load_done = true;
                return true;
            }
            ActivityManager::instance().pop();
            return true;
        }
        if ((_news_load || _image_load_busy) && _view == View::Items) return true;
        if (key == APP_KEY_UP) {
            move_focus(-1);
            return true;
        }
        if (key == APP_KEY_DOWN) {
            if (show_source_filter() && !_source_filter.id.empty() &&
                (item_count() == 0 || g_focus == item_count() - 1) && !_news_cursor.empty()) {
                start_news_load(NewsLoadKind::More);
            } else {
                move_focus(1);
            }
            return true;
        }
        if (key == APP_KEY_OK) {
            if (_view == View::Feeds) open_feed();
            else open_item();
            return true;
        }
        return false;
    }

    bool on_touch(const TouchEvent &event) override
    {
        _auto_page.reset();
        if (_selection.handle_touch(event)) return true;
        if (_feed_menu!=FeedMenu::None) return feed_menu_touch(event);
        if (_source_menu_open) return source_menu_touch(event);
        if (show_source_filter() && event.type == TouchEventType::Tap) {
            const int dx = event.x - M5.Display.width() / 2;
            const int dy = event.y - source_filter_y();
            if (dx * dx + dy * dy <= SOURCE_FILTER_RADIUS * SOURCE_FILTER_RADIUS) {
                open_source_menu();
                return true;
            }
        }
        if (_view == View::Article && _reader_overlay.visible()) {
            handle_reader_overlay_action(_reader_overlay.on_touch(event));
            return true;
        }

        if (event.type == TouchEventType::Back) {
            if (_confirm_wallpaper_save) cancel_wallpaper_save();
            else on_key(APP_KEY_BACK);
            return true;
        }

        if (_view == View::Article && _confirm_wallpaper_save) {
            if (event.type == TouchEventType::Tap) {
                int choice = wallpaper_save_choice_at(event.x, event.y);
                if (choice == 0) cancel_wallpaper_save();
                else if (choice == 1) confirm_wallpaper_save();
            }
            return true;
        }

        if (_view == View::Feeds) {
            if (event.type == TouchEventType::Tap && event.y >= M5.Display.height() - FEED_TAB_H) {
                show_feed_tab(event.x >= M5.Display.width() / 2);
                return true;
            }
            if (event.type == TouchEventType::Tap && feed_add_rect().contains(event.x, event.y)) {
                add_feed();
                return true;
            }
            if (!_online && event.type == TouchEventType::LongPress) {
                const int index=hit_row(event.y);
                if(index>=0) {
                    g_focus=_editing_feed=index;
                    _feed_menu=FeedMenu::Actions; _feed_menu_focus=0; redraw_list();
                }
                return true;
            }
        }

        if (event.type == TouchEventType::Tap && header_layout::contains(event.y,
                _view == View::Article ? article_header_height() : TOP_H)) {
            // Clock and state icons are not invisible back/page buttons.
            return true;
        }

        if (_view == View::Article) {
            if (bing_wallpaper_mode()) {
#if CONFIG_IDF_TARGET_ESP32S31
                if (event.type == TouchEventType::LongPress) {
                    _wallpaper_manual_orientation = true;
                    stop_wallpaper_motion();
                    const bool landscape = M5.Display.width() > M5.Display.height();
                    if (set_wallpaper_rotation(landscape ? 0 : 1)) draw_article();
                    return true;
                }
#endif
                if (event.type == TouchEventType::SwipeLeft) {
                    switch_bing_wallpaper(1);
                    return true;
                }
                if (event.type == TouchEventType::SwipeRight) {
                    switch_bing_wallpaper(-1);
                    return true;
                }
                if (event.type != TouchEventType::Tap) return false;
                int w = M5.Display.width();
                if (event.x < w / 3) switch_bing_wallpaper(-1);
                else if (event.x > (w * 2) / 3) switch_bing_wallpaper(1);
                else begin_wallpaper_save();
                return true;
            }
            if (event.type == TouchEventType::LongPress) {
                select_article_text(event.x, event.y);
                return true;
            }
            const int swipe_page=reader_swipe_page_direction(event);
            if (swipe_page) {
                _swipe_animation=reader_swipe_animation(event);
                if (swipe_page>0) next_article_page(); else prev_article_page();
                _swipe_animation=0;
                return true;
            }
            if (event.type != TouchEventType::Tap) return false;
            int w = M5.Display.width();
            const auto tap=reader_tap_action(event.x,event.y,w,M5.Display.height());
            if (!tap.page) {
                open_reader_settings();
            } else {
                _swipe_animation=tap.animation;
                if (tap.page>0) next_article_page(); else prev_article_page();
                _swipe_animation=0;
            }
            return true;
        }

        if ((_news_load || _image_load_busy) && _view == View::Items) return true;
        if (event.type == TouchEventType::SwipeUp || event.type == TouchEventType::SwipeDown) {
            const bool older = event.type == TouchEventType::SwipeUp;
            if (_view == View::Items && !_current_feed_url.empty()) {
                if (!older && g_scroll == 0) {
                    start_news_load(NewsLoadKind::Refresh);
                    return true;
                }
                if (older && g_scroll >= std::max(0, item_count() - visible_rows())) {
                    if (!_news_cursor.empty()) start_news_load(NewsLoadKind::More);
                    return true;
                }
            }
            scroll_list(older ? visible_rows() : -visible_rows());
            return true;
        }
        if (event.type == TouchEventType::Tap) {
            int idx = hit_row(event.y);
            if (idx >= 0) {
                g_focus = idx;
                if (_view == View::Feeds) open_feed();
                else open_item();
                return true;
            }
        }
        return false;
    }

private:
    enum class View { Feeds, Items, Article };
    enum class FeedEdit {AddName,AddUrl,Name,Url};
    enum class NewsLoadKind {Open, Refresh, More, Detail, Catalog, AddSource};
    static constexpr int FEED_TAB_H = 64;
    static constexpr int FEED_FOOTER_H = 76 + FEED_TAB_H;
    static constexpr int SOURCE_FILTER_RADIUS = 24;
    static constexpr int SOURCE_FILTER_MIN_FOOTER = 2 * SOURCE_FILTER_RADIUS + 12;

    struct NewsLoad {
        explicit NewsLoad(NewsLoadKind type) : kind(type) {}
        NewsLoadKind kind;
        std::string url;
        std::vector<RssItem> items;
        std::string cursor;
        RssOnlineConfig online;
        std::vector<RssFeed> categories;
        std::vector<RssOnlineSource> sources;
        int status = 0;
        std::atomic_bool finished{false};
        RssImageMode image_mode = RssImageMode::NasGray4;
        bool ok = false;
        bool brief = false;
        bool external_stack = true;
    };
    enum class FeedMenu {None,Actions,Delete};
    FeedMenu _feed_menu=FeedMenu::None;
    int _feed_menu_focus=0,_editing_feed=-1;
    std::string _new_feed_name;
    bool _pending_feed_url = false;
    bool _online = false;
    std::string _pending_online_url;
    std::string _online_notification;
    std::vector<RssFeed> _legacy_nas_feeds;
    std::vector<RssFeed> _online_feeds;
    std::vector<RssOnlineSource> _online_sources;
    bool _all_items_feed = false;
    RssOnlineSource _source_filter;
    bool _source_list_pending = false;
    struct {
        std::vector<RssItem> items;
        std::string cursor;
        int focus = 0;
        int scroll = 0;
        bool brief = false;
    } _all_items;
    bool _source_menu_open = false;
    int _source_menu_focus = 0;
    int _source_menu_scroll = 0;
    app_status_bar::State _status_bar;
    const char* status_title()const {
        if (bing_wallpaper_mode()) return ui_locale::text(ui_locale::TextId::BingWallpaper);
        if (_view == View::Feeds) return ui_locale::text(ui_locale::TextId::RssNews);
        if (_view == View::Article) return _article_source.empty() ?
            ui_locale::text(ui_locale::TextId::RssNews) : _article_source.c_str();
        if (_view == View::Items && news_list_loading()) return ui_locale::text(ui_locale::TextId::Fetching);
        if (_view == View::Items && _news_error_until) return ui_locale::text(ui_locale::TextId::FetchParseFailed);
        if (_view == View::Items && !_source_filter.id.empty()) return _source_filter.name.c_str();
        if (!_current_feed_title.empty()) return _current_feed_title.c_str();
        return ui_locale::text(ui_locale::TextId::RssNews);
    }

    app_status_bar_layout::Rect feed_add_rect()const {
        return {M5.Display.width() - 88, list_bottom() + 6, 72, 64};
    }
    bool show_source_filter() const { return _view == View::Items && _all_items_feed; }
    bool news_list_loading() const { return _source_list_pending || (_news_load && !_discard_news_load); }

    int list_bottom() const {
        const int height = M5.Display.height();
        if (_view == View::Feeds) return height - FEED_FOOTER_H;
        if (!show_source_filter()) return height;
        // Use the existing space below the last full row when it fits the button.
        const int row = row_height();
        const int available = height - TOP_H - 6;
        const int rows = std::max(1, available / row);
        if (available - rows * row >= SOURCE_FILTER_MIN_FOOTER) return TOP_H + rows * row + 6;
        return height - SOURCE_FILTER_MIN_FOOTER;
    }
    int source_filter_y() const { return (list_bottom() + M5.Display.height()) / 2; }
    const std::vector<RssFeed> &visible_feeds() const { return _online ? _online_feeds : g_feeds; }

    void show_feed_tab(bool online)
    {
        if (_online == online && (!online || _news_load || !_online_feeds.empty())) return;
        _online = online;
        g_focus = g_scroll = 0;
        g_status.clear();
        if (_online && !_news_load) start_online_load(NewsLoadKind::Catalog);
        else redraw_list();
    }

    void add_feed()
    {
        using ui_locale::TextId;
        if (!_online) {
            edit_feed(FeedEdit::AddName);
            return;
        }
        if (_news_load) return;
        if (!load_rss_online_config().ready()) {
            launch_rss_online_settings();
            return;
        }
        TextInputOptions options;
        options.title = ui_locale::text(TextId::FeedAddress);
        options.initial_text = "https://";
        options.max_bytes = rss_feeds::url_limit;
        options.start_in_chinese = false;
        options.unified_status_bar = true;
        options.validate = [](const std::string &input) -> std::string {
            return rss_feeds::valid_url(rss_feeds::trim(input)) ? "" :
                ui_locale::text(TextId::FeedAddressInvalid);
        };
        launch_text_input(options, [this](const std::string &input) {
            _pending_online_url = rss_feeds::trim(input);
        });
    }

    bool apply_feeds(std::vector<RssFeed> updated,int focus) {
        auto saved = updated;
        saved.insert(saved.end(), _legacy_nas_feeds.begin(), _legacy_nas_feeds.end());
        if(!rss_feeds::save(RSS_CONFIG_PATH,saved)) {
            g_status=ui_locale::text(ui_locale::TextId::FeedSaveFailed); return false;
        }
        g_feeds.swap(updated);
        g_focus=std::clamp(focus,0,std::max(0,int(g_feeds.size())-1));
        ensure_focus_visible();
        _feed_focus=g_focus; _feed_scroll=g_scroll;
        g_status=ui_locale::text(ui_locale::TextId::FeedSaved);
        return true;
    }
    void edit_feed(FeedEdit kind) {
        if(kind==FeedEdit::AddName) { _editing_feed=-1; _new_feed_name.clear(); }
        const bool name=kind==FeedEdit::AddName || kind==FeedEdit::Name;
        const bool adding=kind==FeedEdit::AddName || kind==FeedEdit::AddUrl;
        if(!adding && (_editing_feed<0 || _editing_feed>=int(g_feeds.size())))return;
        _feed_menu=FeedMenu::None;
        TextInputOptions options;
        options.title=ui_locale::text(name ? ui_locale::TextId::FeedName : ui_locale::TextId::FeedAddress);
        options.initial_text=adding ? (name ? "" : "https://") :
            name ? g_feeds[_editing_feed].title : g_feeds[_editing_feed].url;
        options.max_bytes=name ? rss_feeds::name_limit : rss_feeds::url_limit;
        options.start_in_chinese=name;
        options.unified_status_bar=true;
        options.validate=[this,name,adding](const std::string& input)->std::string {
            const auto value=rss_feeds::trim(input);
            if(name && !rss_feeds::valid_name(value))return ui_locale::text(ui_locale::TextId::FeedNameInvalid);
            if(!name) {
                if(!rss_feeds::valid_url(value))return ui_locale::text(ui_locale::TextId::FeedAddressInvalid);
                if (value == BING_RSS_URL) return ui_locale::text(ui_locale::TextId::BingWallpaperHomeHint);
                if (rss_http::mypaper_keyed_url(value)) return ui_locale::text(ui_locale::TextId::RssConfigureOnline);
                if(rss_feeds::duplicate_url(g_feeds,value,adding ? -1 : _editing_feed))
                    return ui_locale::text(ui_locale::TextId::FeedAddressDuplicate);
            }
            return {};
        };
        launch_text_input(options,[this,kind](const std::string& input) {
            const auto value=rss_feeds::trim(input);
            if(kind==FeedEdit::AddName) { _new_feed_name=value; _pending_feed_url=true; return; }
            auto updated=g_feeds;
            if(kind==FeedEdit::AddUrl) {
                updated.push_back({_new_feed_name,value});
                apply_feeds(std::move(updated),int(g_feeds.size()));
            } else if(_editing_feed>=0 && _editing_feed<int(updated.size())) {
                if(kind==FeedEdit::Name)updated[_editing_feed].title=value;
                else updated[_editing_feed].url=value;
                apply_feeds(std::move(updated),_editing_feed);
            }
        });
    }
    int feed_menu_count()const {return _feed_menu==FeedMenu::Delete ? 2 : 4;}
    int feed_menu_row_height()const {return std::max(64,system_font::line_height()+24);}
    int feed_menu_header_height()const {return 2*system_font::line_height()+32;}
    app_status_bar_layout::Rect feed_menu_rect()const {
        const int height=feed_menu_header_height()+feed_menu_count()*feed_menu_row_height()+16;
        return {48,std::max(TOP_H+16,(int(M5.Display.height())-height)/2),int(M5.Display.width())-96,height};
    }
    app_status_bar_layout::Rect feed_menu_row(int index)const {
        const auto r=feed_menu_rect();
        return {r.x+16,r.y+feed_menu_header_height()+index*feed_menu_row_height(),r.w-32,feed_menu_row_height()};
    }
    void draw_feed_menu() {
        if(_feed_menu==FeedMenu::None || _editing_feed<0 || _editing_feed>=int(g_feeds.size()))return;
        const auto r=feed_menu_rect();
        M5.Display.fillRoundRect(r.x,r.y,r.w,r.h,8,TFT_WHITE);
        M5.Display.drawRoundRect(r.x,r.y,r.w,r.h,8,TFT_BLACK);
        const auto title=_feed_menu==FeedMenu::Delete ?
            std::string(ui_locale::text(ui_locale::TextId::DeleteFeedQuestion)) :
            std::string(ui_locale::text(ui_locale::TextId::RssFeeds));
        system_font::draw_center(M5.Display,system_font::ellipsize(title,r.w-32),M5.Display.width()/2,r.y+12);
        system_font::draw_center(M5.Display,system_font::ellipsize(g_feeds[_editing_feed].title,r.w-32),
            M5.Display.width()/2,r.y+system_font::line_height()+20);
        for(int i=0;i<feed_menu_count();++i) {
            const auto row=feed_menu_row(i);
            using ui_locale::TextId;
            const TextId actions[]={TextId::EditFeedName,TextId::EditFeedAddress,TextId::Delete,TextId::Cancel};
            const auto id=_feed_menu==FeedMenu::Delete ? (i==0 ? TextId::Delete : TextId::Cancel) : actions[i];
            list_focus::draw(M5.Display,row.x,row.y,row.h,i==_feed_menu_focus);
            system_font::draw_left(M5.Display,system_font::ellipsize(ui_locale::text(id),row.w-40),
                row.x+list_focus::text_inset(),row.y+(row.h-system_font::line_height())/2);
            M5.Display.drawFastHLine(row.x,row.y+row.h-1,row.w,TFT_BLACK);
        }
    }
    void choose_feed_menu() {
        if(_feed_menu==FeedMenu::Actions) {
            if(_feed_menu_focus<2) {edit_feed(_feed_menu_focus==0 ? FeedEdit::Name : FeedEdit::Url);return;}
            if(_feed_menu_focus==2) {_feed_menu=FeedMenu::Delete;_feed_menu_focus=1;redraw_list();return;}
        } else if(_feed_menu==FeedMenu::Delete && _feed_menu_focus==0 &&
                  _editing_feed>=0 && _editing_feed<int(g_feeds.size())) {
            auto updated=g_feeds; updated.erase(updated.begin()+_editing_feed);
            apply_feeds(std::move(updated),_editing_feed);
        }
        _feed_menu=FeedMenu::None;redraw_list();
    }
    bool feed_menu_key(int key) {
        if(key==APP_KEY_BACK) {_feed_menu=FeedMenu::None;redraw_list();}
        else if(key==APP_KEY_UP || key==APP_KEY_DOWN) {
            _feed_menu_focus=(_feed_menu_focus+(key==APP_KEY_UP ? feed_menu_count()-1 : 1))%feed_menu_count();
            redraw_list();
        } else if(key==APP_KEY_OK)choose_feed_menu();
        return true;
    }
    bool feed_menu_touch(const TouchEvent& event) {
        if(event.type==TouchEventType::Back)return feed_menu_key(APP_KEY_BACK);
        if(event.type!=TouchEventType::Tap)return true;
        if(!feed_menu_rect().contains(event.x,event.y))return feed_menu_key(APP_KEY_BACK);
        for(int i=0;i<feed_menu_count();++i)if(feed_menu_row(i).contains(event.x,event.y)) {
            _feed_menu_focus=i;choose_feed_menu();break;
        }
        return true;
    }

    struct ArticleImageLoadResult {
        uint32_t generation = 0;
        std::vector<ArticleImage> images;
        std::vector<RssImageRef> attempted;
    };

    struct ArticleImageLoadJob {
        uint32_t generation = 0;
        std::vector<RssImageRef> refs;
        QueueHandle_t result_queue = nullptr;
        const std::atomic_bool *cancel_requested = nullptr;
        bool external_stack = false;
    };

    View _view = View::Feeds;
    bool _seen_show = false;
    const Entry _entry;
    bool _network_ok = false;
    std::string _current_feed_title;
    std::string _article_source;
    std::string _current_feed_url;
    std::string _news_cursor;
    std::shared_ptr<NewsLoad> _news_load;
    std::unique_ptr<RssItem> _news_article;
    struct ArticleTextRange { size_t first, end; };
    struct ArticleTranslation { ArticleTextRange range; std::string text; };
    std::vector<EpubContentBlock> _article_body;
    std::vector<ArticleTranslation> _article_translations;
    std::string _translated_article_title;
    std::vector<size_t> _comparison_starts;
    int _comparison_divider_y = 0;
    int _comparison_translation_y = 0;
    RssImageMode _news_article_mode = RssImageMode::NasGray4;
    int64_t _news_error_until = 0;
    bool _news_brief = false;
    bool _discard_news_load = false;
    bool _confirm_wallpaper_save = false;
    int _wallpaper_save_choice = 0;
#if CONFIG_IDF_TARGET_ESP32S31
    mypaper::board::s31::Accelerometer _wallpaper_accel;
    mypaper::board::s31::GravityOrientation _wallpaper_candidate =
        mypaper::board::s31::GravityOrientation::Unknown;
    int64_t _wallpaper_sample_us = 0;
    int64_t _wallpaper_candidate_us = 0;
    uint8_t _wallpaper_base_rotation = 0;
    bool _wallpaper_accel_attempted = false;
    bool _wallpaper_manual_orientation = false;
#endif
    int _feed_focus = 0;
    int _feed_scroll = 0;
    int _non_quality_refresh_count = 0;
    bool _post_image_quality_pending = false;
    QueueHandle_t _image_result_queue = nullptr;
    bool _image_load_busy = false;
    std::atomic_bool _cancel_image_load{false};
    bool _exit_when_image_load_done = false;
    bool _article_images_need_redraw = false;
    uint32_t _article_generation = 0;
    uint32_t _image_load_generation = 0;
    int _image_load_page = -1;
    int64_t _image_task_retry_at = 0;
    std::vector<RssImageRef> _pending_image_refs;
    ReaderOverlay _reader_overlay;
    ui::ReaderTextSelection _selection;
    int _swipe_animation=0;
    ReaderAutoPage _auto_page;
    ReaderFrameCache _article_frame;
    ReaderFrameHistory _article_frames;
    int _article_frame_origin = -1;

    bool rss_cache_enabled() const {
        return MYPAPER_EPD_USE_2D_ENGINE && !M5.Display.getPanel()->getDither();
    }
    void open_reader_settings() {
        _reader_overlay.open(ReaderOverlay::Tab::Settings);
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        draw_topbar(status_title());
        _reader_overlay.draw();
        M5.Display.display();
        M5.Display.endWrite();
    }
    void invalidate_article_frame() {
        _article_frames.clear();
        _article_frame.reset();
        _article_frame_origin = -1;
    }
    void run_article_prefetch() {
#if MYPAPER_EPD_USE_2D_ENGINE
        if (_view != View::Article || _reader_overlay.visible() || _image_load_busy ||
            M5.Display.displayBusy() || !rss_cache_enabled()) return;
        const int next = g_page + 1;
        if (next >= (int)g_article_pages.size()) return;
        if (_article_frame_origin != g_page) {
            _article_frames.remember(_article_frame);
            _article_frame.reset();
            // Wait for this page's image batch before caching its pixels.
            if (page_has_pending_images(next)) return;
            _article_frame_origin = g_page;
            unsigned images = 0;
            std::string text;
            for (const auto &item : g_article_pages[next]) {
                if (item.type == document_layout::PageItemType::Image && ++images > 1) return;
                if (item.type == document_layout::PageItemType::Text) text += item.text + '\n';
            }
            if (!text.empty() && !reader_text_renderer().preparePage(text)) return;
            _article_frame.begin(uint64_t(next + 1), article_header_height() + reader_style_get(ReaderProfile::Rss).margin_top);
            if (!_article_frame.buffer->createForPanel(*M5.Display.getPanel(), M5.Display.getRotation())) {
                _article_frame.reset(); return;
            }
            if (reader_background_enabled(ReaderProfile::Rss))
                reader_background_draw(*_article_frame.buffer, M5.Display.width(), M5.Display.height(), ReaderProfile::Rss);
            return;
        }
        if (!_article_frame.buffer || _article_frame.ready) return;
        _article_frame.buffer->startWrite();
        draw_article_content(*_article_frame.buffer, next, _article_frame.item++, &_article_frame.cursor);
        _article_frame.buffer->endWrite();
        _article_frame.ready = _article_frame.item >= g_article_pages[next].size();
        if (_article_frame.ready) ESP_LOGI(TAG, "prefetch framebuffer ready page=%d", next + 1);
#endif
    }

    void handle_reader_overlay_action(ReaderOverlay::Action action)
    {
        if (action == ReaderOverlay::Action::None) return;
        if (action == ReaderOverlay::Action::OpenFont) {
            launch_reader_font_picker(ReaderProfile::Rss);
            return;
        }
        if (action == ReaderOverlay::Action::OpenBackground) {
            launch_reader_background_picker(ReaderProfile::Rss);
            return;
        }
        if (action == ReaderOverlay::Action::OpenBookCover) {
            launch_reader_book_cover_picker(ReaderProfile::Rss);
            return;
        }

        if (action == ReaderOverlay::Action::Close) _reader_overlay.commit_pending_seek();
        bool apply_layout = _reader_overlay.settings_dirty();
        _reader_overlay.close();
        if (apply_layout) {
            if (g_focus >= 0 && g_focus < (int)g_items.size()) {
                if (reader_style_get(ReaderProfile::Rss).show_images && g_article_images.empty()) {
                    prepare_article_image_placeholders(selected_article());
                } else if (!reader_style_get(ReaderProfile::Rss).show_images) {
                    clear_article_images();
                    _pending_image_refs.clear();
                }
            }
            rebuild_article_lines(false);
            _reader_overlay.clear_settings_dirty();
        }
        draw_article();
    }

    const char *network_hint(bool failed) const
    {
        const bool cellular = wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_CELLULAR;
        return ui_locale::text(failed
            ? (cellular ? ui_locale::TextId::ConfigureCellularHint : ui_locale::TextId::ConfigureWifiHint)
            : (cellular ? ui_locale::TextId::ConnectingCellular : ui_locale::TextId::LoadingWifi));
    }

    bool connect_network()
    {
        if (wifi_setting_is_connected()) return true;
        esp_err_t err = wifi_setting_connect_saved(CONFIG_WIFI_SETTING_CONNECT_TIMEOUT_MS);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "network connect failed: %s", esp_err_to_name(err));
            return false;
        }
        return true;
    }

    void release_network()
    {
        // Apply the selected transport's lifecycle policy (4G stays registered).
        wifi_setting_release();
    }

    static bool fetch_url_once(const std::string &url, std::string *body)
    {
        if (!body) return false;
        body->clear();
        esp_http_client_config_t cfg = {};
        cfg.url = url.c_str();
        cfg.timeout_ms = 12000;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.user_agent = "MyPaperS3 RSS Reader";
        // Keep hostname/SNI verification; only restrict address resolution.
        cfg.addr_type = HTTP_ADDR_TYPE_INET;
        cfg.disable_auto_redirect = true; // Streaming open/read needs an explicit loop.
        cfg.max_redirection_count = rss_http::max_redirects;
        std::string location;
        cfg.user_data = &location;
        cfg.event_handler = [](esp_http_client_event_t* event) -> esp_err_t {
            if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value
                && !strcasecmp(event->header_key, "Location"))
                *static_cast<std::string*>(event->user_data) = event->header_value;
            return ESP_OK;
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) return false;
        // Every RSS request uses a fresh handle, so keeping the HTTP/1.1
        // connection alive only makes unframed feeds wait for a timeout.
        esp_http_client_set_header(client, "Connection", "close");
        std::string current_url = url;
        std::vector<std::string> visited{url};
        int64_t content_length = -1;
        bool chunked = false, response_ready = false;
        int status = 0;
        for (unsigned hop = 0; hop <= rss_http::max_redirects; ++hop) {
            location.clear();
            log_feed_dns(current_url);
            ESP_LOGI(TAG, "feed connect begin family=IPv4 hop=%u url=%s", hop, rss_http::log_url(current_url).c_str());
            const int64_t connect_start = esp_timer_get_time();
            esp_err_t err = esp_http_client_open(client, 0);
            if (err != ESP_OK) {
                const int socket_errno = esp_http_client_get_errno(client);
                ESP_LOGW(TAG, "open failed %s: %s family=IPv4 errno=%d time=%lld ms",
                         rss_http::log_url(current_url).c_str(), esp_err_to_name(err), socket_errno,
                         (esp_timer_get_time() - connect_start) / 1000);
                log_tls_heap("feed-open-failed");
                break;
            }
            content_length = esp_http_client_fetch_headers(client);
            chunked = esp_http_client_is_chunked_response(client);
            status = esp_http_client_get_status_code(client);
            ESP_LOGI(TAG, "feed response status=%d content_length=%lld chunked=%d time=%lld ms",
                     status, (long long)content_length, chunked ? 1 : 0,
                     (esp_timer_get_time() - connect_start) / 1000);
            if (!rss_http::redirect_status(status)) {
                response_ready = status >= 200 && status < 300;
                break;
            }
            std::string next;
            if (hop == rss_http::max_redirects ||
                !rss_http::redirect_target(current_url, location, next) ||
                std::find(visited.begin(), visited.end(), next) != visited.end()) {
                ESP_LOGW(TAG, "feed redirect rejected: hop=%u location=%s", hop, rss_http::log_url(location).c_str());
                break;
            }
            ESP_LOGI(TAG, "feed redirect status=%d target=%s", status, rss_http::log_url(next).c_str());
            // Discard redirect bodies by closing, rather than mixing HTML into RSS.
            esp_http_client_close(client);
            if (esp_http_client_set_url(client, next.c_str()) != ESP_OK) break;
            current_url = std::move(next);
            visited.push_back(current_url);
        }
        if (!response_ready) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        // The connection/handshake may legitimately need the longer timeout,
        // but a news feed that sends no body data for two seconds has stalled.
        esp_http_client_set_timeout_ms(client, 2000);
        char *buf = (char *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) buf = (char *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!buf) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        if (content_length > 0) {
            body->reserve((size_t)std::min<int64_t>(content_length, MAX_FEED_BYTES));
        } else {
            body->reserve(64 * 1024);
        }
        const bool length_framed = !chunked && content_length >= 0;
        HttpDocumentEndDetector document_end;
        bool document_complete = false;
        while ((int)body->size() < MAX_FEED_BYTES && !document_complete) {
            if (esp_http_client_is_complete_data_received(client)) break;
            int want = 4096;
            if (length_framed) {
                const int64_t remaining = content_length - static_cast<int64_t>(body->size());
                if (remaining <= 0) break;
                want = static_cast<int>(std::min<int64_t>(want, remaining));
            }
            int n = esp_http_client_read(client, buf, want);
            if (n <= 0) break;
            body->append(buf, n);
            if (!length_framed) {
                for (int i = 0; i < n; ++i) {
                    if (document_end.consume(buf[i])) {
                        document_complete = true;
                        break;
                    }
                }
                // esp_http_client_read() normally fills `want`. A shorter
                // unframed read means the transport timed out or closed after
                // returning its last partial block; do not immediately wait
                // for a second timeout.
                if (n < want && !document_complete &&
                    !esp_http_client_is_complete_data_received(client)) {
                    break;
                }
            }
        }
        const bool transport_complete = esp_http_client_is_complete_data_received(client);
        const bool response_complete = length_framed
                                           ? content_length >= 0 &&
                                                 static_cast<int64_t>(body->size()) >= content_length
                                           : document_complete || transport_complete;
        if (!length_framed && !document_complete && !body->empty() && !rss_http::mypaper_keyed_url(url)) {
            const size_t tail_start = body->size() > 96 ? body->size() - 96 : 0;
            std::string tail = body->substr(tail_start);
            for (char &c : tail) {
                unsigned char uc = (unsigned char)c;
                if (uc < 0x20 || uc == 0x7f) c = ' ';
            }
            ESP_LOGW(TAG, "feed stream ended without document marker bytes=%u tail=%s",
                     (unsigned)body->size(), tail.c_str());
        }
        heap_caps_free(buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return status >= 200 && status < 300 && !body->empty() && response_complete;
    }

    static bool fetch_url(const std::string &url, std::string *body)
    {
        if (rss_http::mypaper_keyed_url(url) && url.compare(0, 8, "https://") != 0) return false;
        if (fetch_url_once(url, body)) return true;
        if (rss_http::mypaper_keyed_url(url)) return false;
        std::string best_partial = body ? *body : std::string();
        if (url.rfind("https://", 0) == 0) {
            std::string http_url = "http://" + url.substr(8);
            ESP_LOGW(TAG, "retry without TLS: %s", http_url.c_str());
            if (fetch_url_once(http_url, body)) return true;
            if (body && best_partial.size() > body->size()) *body = std::move(best_partial);
        }
        // Both transports may be backed by the same streaming proxy. Preserve
        // only completely closed RSS items from the better partial response;
        // parse_rss_items() intentionally ignores the unfinished final item.
        if (body && !body->empty()) {
            const size_t last_item = body->rfind("</item>");
            if (last_item != std::string::npos) {
                body->resize(last_item + 7);
                ESP_LOGW(TAG, "using partial feed snapshot bytes=%u",
                         (unsigned)body->size());
                return true;
            }
        }
        return false;
    }

    static bool download_url_to_file_once(const std::string &url,
                                          const std::string &path,
                                          const std::atomic_bool *cancel_requested)
    {
        if (cancel_requested && cancel_requested->load()) return false;
        esp_http_client_config_t cfg = {};
        cfg.url = url.c_str();
        cfg.timeout_ms = 15000;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.user_agent = "MyPaperS3 RSS Reader";
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) return false;
        esp_http_client_set_header(client, "Connection", "close");

        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "image open failed %s: %s", rss_http::log_url(url).c_str(), esp_err_to_name(err));
            esp_http_client_cleanup(client);
            return false;
        }
        const int64_t content_length = esp_http_client_fetch_headers(client);
        const bool chunked = esp_http_client_is_chunked_response(client);
        int status = esp_http_client_get_status_code(client);
        if (status < 200 || status >= 300) {
            ESP_LOGW(TAG, "image http status=%d url=%s", status, rss_http::log_url(url).c_str());
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        if (!chunked && content_length > MAX_IMAGE_BYTES) {
            ESP_LOGW(TAG, "image too large content_length=%lld url=%s",
                     (long long)content_length, rss_http::log_url(url).c_str());
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }

        FILE *fp = fopen(path.c_str(), "wb");
        if (!fp) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }

        char *buf = (char *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) buf = (char *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!buf) {
            fclose(fp);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }

        int total = 0;
        bool ok = true;
        while (total < MAX_IMAGE_BYTES) {
            if (cancel_requested && cancel_requested->load()) {
                ok = false;
                break;
            }
            // The EPD scan streams its frame from PSRAM through GDMA. Keep
            // image network/SD transfers out of that short critical window.
            while (M5.Display.displayBusy()) {
                if (cancel_requested && cancel_requested->load()) {
                    ok = false;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            if (!ok) break;
            if (esp_http_client_is_complete_data_received(client)) break;
            int want = 4096;
            if (!chunked && content_length >= 0) {
                const int64_t remaining = content_length - total;
                if (remaining <= 0) break;
                want = static_cast<int>(std::min<int64_t>(want, remaining));
            }
            int n = esp_http_client_read(client, buf, want);
            if (n < 0) {
                ok = false;
                break;
            }
            if (n == 0) break;
            if (fwrite(buf, 1, n, fp) != (size_t)n) {
                ok = false;
                break;
            }
            total += n;
        }
        if (total >= MAX_IMAGE_BYTES ||
            (image_ext_from_url(url) == ".gray4" && !esp_http_client_is_complete_data_received(client)))
            ok = false;

        heap_caps_free(buf);
        fclose(fp);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        if (!ok || total == 0) {
            remove(path.c_str());
            return false;
        }
        ESP_LOGI(TAG, "image downloaded url=%s bytes=%d path=%s", rss_http::log_url(url).c_str(), total, path.c_str());
        return true;
    }

    static bool download_url_to_file(const std::string &url,
                                     const std::string &path,
                                     const std::atomic_bool *cancel_requested)
    {
        if (cancel_requested && cancel_requested->load()) return false;
        const bool https = url.rfind("https://", 0) == 0;
        const bool managed = rss_http::mypaper_keyed_url(url);
        if (managed && !https) return false;
        if (https) log_tls_heap("image-before");
        const bool downloaded = download_url_to_file_once(url, path, cancel_requested);
        if (https) log_tls_heap(downloaded ? "image-ok" : "image-failed");
        if (downloaded) return true;
        if (cancel_requested && cancel_requested->load()) return false;
        if (https && !managed) {
            std::string http_url = "http://" + url.substr(8);
            ESP_LOGW(TAG, "retry image without TLS: %s", http_url.c_str());
            return download_url_to_file_once(http_url, path, cancel_requested);
        }
        return false;
    }

    static bool load_single_article_image(const RssImageRef &ref,
                                          ArticleImage *image,
                                          const std::atomic_bool *cancel_requested = nullptr)
    {
        if (!image) return false;
        if (ref.url.empty()) return false;
        if (cancel_requested && cancel_requested->load()) return false;
        app_paths::ensure_dir(app_paths::rss_image_cache_dir());
        auto load_url = [&](const std::string &url, const std::string &ext) {
            ArticleImage out;
            out.url = ref.url;
            out.path = cache_path_for_image_url(url, ext);
            out.ext = ext;
            if (!file_exists(out.path) && !download_url_to_file(url, out.path, cancel_requested))
                return false;
            if (cancel_requested && cancel_requested->load()) return false;
            if (!probe_image_size(out.path, ext, &out.width, &out.height, &out.progressive)) {
                ESP_LOGW(TAG, "image probe failed path=%s", out.path.c_str());
                remove(out.path.c_str());
                return false;
            }
            *image = std::move(out);
            return true;
        };
        const std::string ext = image_ext_from_url(ref.url);
        if (ext.empty()) return false;
        if (load_url(ref.url, ext)) return true;
        if (cancel_requested && cancel_requested->load()) return false;
        if (ext == ".gray4" && rss_http::mypaper_keyed_url(ref.url)) {
            const auto path_end = ref.url.find_first_of("?#");
            const size_t length = path_end == std::string::npos ? ref.url.size() : path_end;
            const std::string jpeg = ref.url.substr(0, length - ext.size()) + ".jpg";
            ESP_LOGW(TAG, "RSS gray4 unavailable; trying cached or upstream NAS JPEG");
            if (load_url(jpeg, ".jpg")) return true;
        }
        ESP_LOGW(TAG, "image unavailable url=%s", rss_http::log_url(ref.url).c_str());
        return false;
    }

    void parse_article_body(const RssItem &item)
    {
        _article_body.clear();
        if (item.body_html.empty()) return;
        epub_parse_xhtml_blocks(item.body_html, {}, &_article_body, false, true, true,
                               nullptr, nullptr, true);
        for (auto &block : _article_body) {
            if (block.type != EpubContentBlockType::Image) continue;
            const auto href = trim_copy(block.href);
            block.href = normalize_image_url(href);
            if (block.href.empty() && !href.empty())
                rss_http::redirect_target(item.link, href, block.href);
        }
    }

    void prepare_article_image_placeholders(const RssItem &item)
    {
        g_article_images.clear();
        _pending_image_refs.clear();
        auto refs = item.images;
        for (const auto &block : _article_body) {
            if (block.type == EpubContentBlockType::Image)
                add_image_ref(refs, block.href, block.image_width, block.image_height);
        }
        const ReaderStyle rs = reader_style_get(ReaderProfile::Rss);
        for (auto &ref : refs) {
            ArticleImage image;
            image.source_url = ref.url;
            if (image_ext_from_url(ref.url) == ".gray4" && rss_http::mypaper_keyed_url(ref.url)) {
                const int width = std::clamp(content_width(rs), 1, gray4_image::max_edge);
                const int height = std::clamp(content_height(rs), 1, gray4_image::max_edge);
                ref.url = rss_http::with_query_parameter(ref.url, "width", std::to_string(width));
                ref.url = rss_http::with_query_parameter(ref.url, "height", std::to_string(height));
            }
            image.url = ref.url;
            image.ext = image_ext_from_url(ref.url);
            image.path = cache_path_for_image_url(ref.url, image.ext);
            bool cached = file_exists(image.path);
            bool cache_valid = cached &&
                               probe_image_size(image.path, image.ext,
                                                &image.width, &image.height,
                                                &image.progressive);
            if (!cache_valid) {
                if (cached) remove(image.path.c_str());
                image.path.clear();
                _pending_image_refs.push_back(ref);
            }
            if (ref.width > 0 && ref.height > 0) {
                image.layout_width = ref.width;
                image.layout_height = ref.height;
            } else if (cache_valid) {
                image.layout_width = image.width;
                image.layout_height = image.height;
            } else {
                // Older feeds may omit dimensions. Keep a stable box while
                // reading and fit the decoded image inside it.
                image.layout_width = content_width(rs);
                image.layout_height = std::max(1, image.layout_width * 2 / 3);
            }
            g_article_images.push_back(std::move(image));
        }
    }

    static void article_image_load_task(void *argument)
    {
        std::unique_ptr<ArticleImageLoadJob> job(static_cast<ArticleImageLoadJob *>(argument));
        const bool external_stack = job->external_stack;
        auto *result = new ArticleImageLoadResult;
        result->generation = job->generation;

        size_t attempted = 0;
        for (const auto &ref : job->refs) {
            if (job->cancel_requested->load()) break;
            ArticleImage image;
            if (load_single_article_image(ref, &image, job->cancel_requested)) {
                result->images.push_back(std::move(image));
            } else if (job->cancel_requested->load()) {
                break;
            }
            ++attempted;
        }
        job->refs.resize(attempted);
        result->attempted = std::move(job->refs);
        const auto queue = job->result_queue;
        job.reset();
        // Only one producer is active and the activity waits for its result
        // before deleting the queue.
        xQueueSend(queue, &result, portMAX_DELAY);
        if (external_stack) vTaskDeleteWithCaps(nullptr);
        else vTaskDelete(nullptr);
    }

    bool page_references_image(int page, const std::string &url) const
    {
        if (page < 0 || page >= (int)g_article_pages.size()) return false;
        const auto &items = g_article_pages[(size_t)page];
        return std::any_of(items.begin(), items.end(), [&](const auto &item) {
            return item.type == document_layout::PageItemType::Image && item.resource == url;
        });
    }

    bool page_has_pending_images(int page) const
    {
        return std::any_of(_pending_image_refs.begin(), _pending_image_refs.end(),
            [&](const RssImageRef &ref) { return page_references_image(page, ref.url); });
    }

    std::vector<RssImageRef> pending_images_on_page(int page) const
    {
        std::vector<RssImageRef> refs;
        for (const auto &item : g_article_pages[page]) {
            if (item.type != document_layout::PageItemType::Image) continue;
            const auto ref = std::find_if(_pending_image_refs.begin(), _pending_image_refs.end(),
                [&](const RssImageRef &pending) { return pending.url == item.resource; });
            if (ref != _pending_image_refs.end() &&
                std::none_of(refs.begin(), refs.end(), [&](const auto &entry) { return entry.url == ref->url; }))
                refs.push_back(*ref);
        }
        return refs;
    }

    void start_article_image_loader()
    {
        if (_image_load_busy || _pending_image_refs.empty() || !_image_result_queue ||
            esp_timer_get_time() < _image_task_retry_at) return;

        int page = g_page;
        std::vector<RssImageRef> refs;
        if (bing_wallpaper_mode()) {
            refs = _pending_image_refs;
        } else {
            for (; page < (int)g_article_pages.size(); ++page) {
                refs = pending_images_on_page(page);
                if (!refs.empty()) break;
                if (page == g_page && _article_frame_origin == g_page &&
                    _article_frame.buffer && !_article_frame.ready) return;
            }
        }
        if (refs.empty()) return;

        auto *job = new ArticleImageLoadJob;
        job->generation = _article_generation;
        const auto count = refs.size();
        job->refs = std::move(refs);
        job->result_queue = _image_result_queue;
        job->cancel_requested = &_cancel_image_load;
        job->external_stack = true;
        _cancel_image_load = false;

        BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
            article_image_load_task, "rss_images", 8192, job, 3,
            nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (created != pdPASS) {
            ESP_LOGW(TAG, "PSRAM image task stack allocation failed; trying internal RAM");
            job->external_stack = false;
            created = xTaskCreatePinnedToCore(
                article_image_load_task, "rss_images", 8192, job, 3, nullptr, 0);
        }
        if (created != pdPASS) {
            ESP_LOGE(TAG, "image task creation failed pending=%u", (unsigned)count);
            delete job;
            _image_task_retry_at = esp_timer_get_time() + 1000000;
            if (bing_wallpaper_mode()) {
                _pending_image_refs.clear();
                _article_images_need_redraw = true;
            }
            return;
        }
        _image_load_generation = _article_generation;
        _image_load_page = page;
        _image_load_busy = true;
        ESP_LOGI(TAG, "image batch started generation=%lu page=%d images=%u",
                 (unsigned long)_image_load_generation, page + 1, (unsigned)count);
    }

    // Returns true when the activity was closed while completing a download.
    bool poll_article_image_loader()
    {
        if (!_image_load_busy || !_image_result_queue) return false;
        ArticleImageLoadResult *raw = nullptr;
        if (xQueueReceive(_image_result_queue, &raw, 0) != pdTRUE) return false;

        std::unique_ptr<ArticleImageLoadResult> result(raw);
        _image_load_busy = false;
        _cancel_image_load = false;

        if (_exit_when_image_load_done) {
            _exit_when_image_load_done = false;
            ActivityManager::instance().pop();
            return true;
        }
        if (result->generation != _article_generation || _view != View::Article) return false;

        _pending_image_refs.erase(std::remove_if(_pending_image_refs.begin(), _pending_image_refs.end(),
            [&](const RssImageRef &pending) {
                return std::any_of(result->attempted.begin(), result->attempted.end(),
                    [&](const RssImageRef &attempted) { return attempted.url == pending.url; });
            }), _pending_image_refs.end());

        bool page_changed = false;
        for (auto &loaded : result->images) {
            auto image = std::find_if(g_article_images.begin(), g_article_images.end(),
                [&](const ArticleImage &candidate) { return candidate.url == loaded.url; });
            if (image == g_article_images.end()) continue;
            page_changed = page_changed || page_references_image(g_page, loaded.url);
            loaded.source_url = std::move(image->source_url);
            loaded.layout_width = image->layout_width;
            loaded.layout_height = image->layout_height;
            *image = std::move(loaded);
        }
        if (page_changed || bing_wallpaper_mode()) _article_images_need_redraw = true;
        ESP_LOGI(TAG, "image batch complete generation=%lu page=%d attempted=%u loaded=%u visible=%d",
                 (unsigned long)result->generation, _image_load_page + 1, (unsigned)result->attempted.size(),
                 (unsigned)result->images.size(), page_changed ? 1 : 0);
        return false;
    }

    void stop_article_image_loader()
    {
        if (!_image_load_busy || !_image_result_queue) return;
        _cancel_image_load = true;
        ArticleImageLoadResult *raw = nullptr;
        if (xQueueReceive(_image_result_queue, &raw, portMAX_DELAY) == pdTRUE) {
            delete raw;
        }
        _image_load_busy = false;
    }

    void draw_status(const char *title, const char *msg)
    {
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_quality);
        M5.Display.fillScreen(TFT_WHITE);
        M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
        draw_topbar(status_title());
        system_font::draw_center(M5.Display, system_font::ellipsize(title,M5.Display.width()-48), M5.Display.width() / 2, 140);
        system_font::draw_center(M5.Display, msg, M5.Display.width() / 2, 210);
        M5.Display.display();
        M5.Display.endWrite();
    }

    void draw_topbar(const char *title)
    {
        const bool with_separator = _view != View::Article || bing_wallpaper_mode();
        _status_bar.draw(title, with_separator);
    }

    bool article_header_visible() const
    {
        return bing_wallpaper_mode() || reader_style_get(ReaderProfile::Rss).hide_header == 0;
    }

    int article_header_height() const
    {
        return article_header_visible() ? ARTICLE_TOP_H : 0;
    }

    int item_count() const
    {
        if (_view == View::Feeds) return (int)visible_feeds().size();
        return (int)g_items.size();
    }

    static std::string ellipsize_utf8(const std::string &s, size_t max_chars)
    {
        size_t pos = 0;
        size_t chars = 0;
        while (pos < s.size() && chars < max_chars) {
            unsigned char c = (unsigned char)s[pos];
            size_t n = 1;
            if ((c & 0xE0) == 0xC0) n = 2;
            else if ((c & 0xF0) == 0xE0) n = 3;
            else if ((c & 0xF8) == 0xF0) n = 4;
            if (pos + n > s.size()) break;
            pos += n;
            chars++;
        }
        if (pos >= s.size()) return s;
        return s.substr(0, pos) + "...";
    }

    static size_t utf8_advance(const std::string &s, size_t pos)
    {
        if (pos >= s.size()) return pos;
        unsigned char c = (unsigned char)s[pos];
        size_t n = 1;
        if ((c & 0xE0) == 0xC0) n = 2;
        else if ((c & 0xF0) == 0xE0) n = 3;
        else if ((c & 0xF8) == 0xF0) n = 4;
        if (pos + n > s.size()) n = 1;
        return pos + n;
    }

    static std::string normalize_line_text(const std::string &text)
    {
        std::string out;
        out.reserve(text.size());
        bool pending_space = false;
        for (size_t i = 0; i < text.size();) {
            unsigned char c = (unsigned char)text[i];
            if (std::isspace(c)) {
                pending_space = !out.empty();
                while (i < text.size() && std::isspace((unsigned char)text[i])) i++;
                continue;
            }
            if (pending_space) {
                out.push_back(' ');
                pending_space = false;
            }
            size_t next = utf8_advance(text, i);
            out.append(text, i, next - i);
            i = next;
        }
        return trim_copy(out);
    }

    static std::vector<std::string> wrap_text_lines(const std::string &text, int max_width, int max_lines)
    {
        std::vector<std::string> lines;
        std::string clean = normalize_line_text(text);
        size_t pos = 0;

        for (int line = 0; line < max_lines && pos < clean.size(); ++line) {
            size_t start = pos;
            size_t last_fit = pos;
            int width = 0;
            while (pos < clean.size()) {
                size_t next = utf8_advance(clean, pos);
                std::string ch = clean.substr(pos, next - pos);
                int cw = system_font::measure(ch);
                if (cw <= 0) cw = (clean[pos] & 0x80) ? 36 : 20;
                if (width > 0 && width + cw > max_width) break;
                width += cw;
                pos = next;
                last_fit = pos;
            }
            if (last_fit == start) {
                pos = utf8_advance(clean, pos);
                last_fit = pos;
            }
            std::string part = clean.substr(start, last_fit - start);
            pos = last_fit;
            while (!part.empty() && part.back() == ' ') part.pop_back();
            while (pos < clean.size() && clean[pos] == ' ') pos++;
            if (line + 1 == max_lines && pos < clean.size())
                part = system_font::ellipsize(clean.substr(start), max_width);
            lines.push_back(part);
        }
        return lines;
    }

    static int news_metadata_size()
    {
        return std::clamp(system_font::pixel_size() - 6, 18, 40);
    }

    int row_height() const
    {
        if (_view != View::Items) return FEED_ROW_H;
        if (bing_wallpaper_mode()) return NEWS_ROW_H;
        return std::max(NEWS_ROW_H, NEWS_ROW_TOP_PAD + NEWS_TITLE_LINES * system_font::line_height() +
            NEWS_METADATA_GAP + system_font::line_height(news_metadata_size()) + NEWS_ROW_BOTTOM_PAD);
    }

    std::string news_source(const RssItem &item) const
    {
        if (!item.source.empty()) return item.source;
        std::string origin, host;
        if (rss_http::split_url(item.link, origin, host)) {
            auto matches_domain = [&](const char *domain) {
                const size_t length = std::strlen(domain);
                if (host.size() < length) return false;
                const size_t offset = host.size() - length;
                return (offset == 0 || host[offset - 1] == '.') &&
                    strcasecmp(host.c_str() + offset, domain) == 0;
            };
            using ui_locale::TextId;
            if (matches_domain("ithome.com")) return ui_locale::text(TextId::FeedItHome);
            if (matches_domain("wallstreetcn.com")) return ui_locale::text(TextId::FeedWallstreetcn);
            if (matches_domain("sspai.com")) return ui_locale::text(TextId::FeedSspai);
        }
        if (!_current_feed_title.empty() && !rss_http::mypaper_keyed_url(_current_feed_url))
            return _current_feed_title;
        return host;
    }

    void draw_news_row(const RssItem &item, int y, int row_height, int left, int right) const
    {
        const int width = right - left;
        const int title_line_height = system_font::line_height();
        const auto titles = wrap_text_lines(item.title, width, NEWS_TITLE_LINES);
        for (size_t i = 0; i < titles.size(); ++i) {
            system_font::draw_left(M5.Display, titles[i], left,
                y + NEWS_ROW_TOP_PAD + static_cast<int>(i) * title_line_height);
        }

        const int px = news_metadata_size();
        const std::string source = news_source(item);
        const std::string date = app_status_bar::fit(beijing_date(item.date),
                                                     source.empty() ? width : width * 3 / 4, px);
        const int date_width = system_font::measure(date, px);
        const auto label = app_status_bar::fit(source, width - date_width - (date_width ? 12 : 0), px);
        const int center = y + row_height - NEWS_ROW_BOTTOM_PAD - system_font::line_height(px) / 2;
        if (!label.empty())
            system_font::draw_left_sized(M5.Display, label, left, system_font::centered_y(label, center, px), px);
        if (!date.empty())
            system_font::draw_right_sized(M5.Display, date, right, system_font::centered_y(date, center, px), px);
    }

    void ensure_focus_visible()
    {
        int vis = visible_rows();
        if (g_focus < g_scroll) g_scroll = g_focus;
        if (g_focus >= g_scroll + vis) g_scroll = g_focus - vis + 1;
        int max_scroll = std::max(0, item_count() - vis);
        g_scroll = std::max(0, std::min(g_scroll, max_scroll));
    }

    int visible_rows() const
    {
        return std::max(1, (list_bottom() - TOP_H - 6) / row_height());
    }

    void clamp_scroll()
    {
        int max_scroll = std::max(0, item_count() - visible_rows());
        g_scroll = std::max(0, std::min(g_scroll, max_scroll));
    }

    int hit_row(int ty) const
    {
        int y0 = TOP_H;
        if (ty < y0 || ty >= list_bottom()) return -1;
        const int row=(ty-y0)/row_height();
        if(row>=visible_rows())return -1;
        int idx = g_scroll + row;
        return idx >= 0 && idx < item_count() ? idx : -1;
    }

    void move_focus(int delta)
    {
        int n = item_count();
        if (n <= 0) return;
        g_focus = std::clamp(g_focus + delta, 0, n - 1);
        ensure_focus_visible();
        redraw_list();
    }

    void scroll_list(int delta_rows)
    {
        if (item_count() <= 0) return;
        g_scroll += delta_rows;
        clamp_scroll();
        redraw_list();
    }

    void draw_feeds()
    {
        _view = View::Feeds;
        g_focus = 0;
        g_scroll = 0;
        redraw_list();
    }

    void redraw_list()
    {
        const bool news_items = _view == View::Items && !bing_wallpaper_mode();
        M5.Display.startWrite();
        M5.Display.setEpdMode(news_items ? epd_mode_t::epd_text : epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_topbar(status_title());
        int w = M5.Display.width();
        int y0 = TOP_H;
        int rh = row_height();
        int vis = visible_rows();
        for (int i = 0; i < vis; ++i) {
            int idx = g_scroll + i;
            int y = y0 + i * rh;
            if (idx >= item_count()) {
                M5.Display.fillRect(0, y, w, rh, TFT_WHITE);
                continue;
            }
            // Keep the full row as the touch target, but use a light-weight
            // horizontal divider instead of boxing every feed/news title.
            M5.Display.drawFastHLine(PAD, y + rh - 2, w - PAD * 2, TFT_BLACK);
            M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
            if (news_items) {
                draw_news_row(g_items[idx], y, rh, PAD + 12, w - PAD - 14);
            } else if (_view == View::Items) {
                const auto lines = wrap_text_lines(g_items[idx].title, w - PAD * 2 - 26, 3);
                for (size_t i = 0; i < lines.size(); ++i) {
                    system_font::draw_left(M5.Display, lines[i], PAD + 12, y + 8 + static_cast<int>(i) * 42);
                }
            } else {
                list_focus::draw(M5.Display, PAD, y, rh - 2, idx == g_focus);
                const auto line = system_font::ellipsize(visible_feeds()[idx].title, w - PAD * 2 - 24);
                system_font::draw_left(M5.Display, line, PAD + 12, y + 12);
            }
        }
        if (item_count() == 0) {
            M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
            std::string message = g_status;
            if (message.empty() && _view == View::Feeds && !_online)
                message = ui_locale::text(ui_locale::TextId::NoFeedsHint);
            if (message.empty() && show_source_filter()) {
                using ui_locale::TextId;
                if (news_list_loading()) message = ui_locale::text(TextId::Fetching);
                else if (!_source_filter.id.empty()) message = ui_locale::text(TextId::RssNoSourceItems);
            }
            system_font::draw_center(M5.Display, system_font::ellipsize(message,w-48), w / 2, 180);
        }
        if (_view==View::Feeds) {
            const auto add=feed_add_rect();
            system_font::draw_on_background(M5.Display,"+",add.x+(add.w-system_font::measure("+",48))/2,
                system_font::centered_y("+",add.y+add.h/2,48),48,TFT_BLACK,TFT_WHITE);
            if (!g_status.empty() && item_count())
                system_font::draw_left(M5.Display, system_font::ellipsize(g_status, w - 132),
                    PAD + 12, list_bottom() + 20);
            const int tabs_top = M5.Display.height() - FEED_TAB_H;
            const int half = w / 2;
            const int px = std::min(42, system_font::pixel_size());
            M5.Display.drawFastHLine(0, tabs_top, w, TFT_BLACK);
            for (int tab = 0; tab < 2; ++tab) {
                const std::string title = ui_locale::text(tab == 0 ? ui_locale::TextId::RssLocal :
                                                                  ui_locale::TextId::RssOnline);
                const int center = tab * half + half / 2;
                const int label_width = system_font::measure(title, px);
                system_font::draw_left_sized(M5.Display, title, center - label_width / 2,
                    system_font::centered_y(title, tabs_top + 29, px), px);
                if (_online == (tab == 1))
                    M5.Display.fillRect(center - 32, tabs_top + 52, 64, 4, TFT_BLACK);
            }
            draw_feed_menu();
        } else if (show_source_filter()) {
            draw_source_filter();
            if (_source_menu_open) draw_source_menu();
        }
        M5.Display.display();
        M5.Display.endWrite();
    }

    int source_menu_font() const { return std::min(38, system_font::pixel_size()); }
    int source_menu_row_height() const { return std::max(58, system_font::line_height(source_menu_font()) + 16); }

    int source_menu_visible() const
    {
        const int rows = (list_bottom() - TOP_H - 32) / source_menu_row_height() - 1;
        return std::clamp(rows, 1, 8);
    }

    app_status_bar_layout::Rect source_menu_rect() const
    {
        const int inset = std::min(64, (int)M5.Display.width() / 8);
        const int rows = 1 + std::min((int)_online_sources.size(), source_menu_visible());
        const int height = rows * source_menu_row_height();
        const int top = TOP_H + std::max(8, (list_bottom() - TOP_H - height) / 2);
        return {inset, top, M5.Display.width() - 2 * inset, height};
    }

    void draw_source_filter()
    {
        const int x = M5.Display.width() / 2;
        const int y = source_filter_y();
        const bool active = !_source_filter.id.empty();
        if (active) M5.Display.fillCircle(x, y, SOURCE_FILTER_RADIUS, TFT_BLACK);
        else M5.Display.drawCircle(x, y, SOURCE_FILTER_RADIUS, TFT_BLACK);
        const uint16_t color = active ? TFT_WHITE : TFT_BLACK;
        M5.Display.fillRect(x - 12, y - 7, 24, 2, color);
        M5.Display.fillRect(x - 8, y - 1, 16, 2, color);
        M5.Display.fillRect(x - 4, y + 5, 8, 2, color);
    }

    void draw_source_menu()
    {
        const auto box = source_menu_rect();
        const int row_h = source_menu_row_height();
        const int px = source_menu_font();
        const int visible = std::min((int)_online_sources.size(), source_menu_visible());
        M5.Display.fillRect(box.x, box.y, box.w, box.h, TFT_WHITE);
        M5.Display.drawRect(box.x, box.y, box.w, box.h, TFT_BLACK);
        for (int row = 0; row <= visible; ++row) {
            const int option = row ? row + _source_menu_scroll : 0;
            const std::string name = option ? _online_sources[option - 1].name :
                ui_locale::text(ui_locale::TextId::RssAllSources);
            const int y = box.y + row * row_h;
            const int left = box.x + 12;
            if (row < visible) M5.Display.drawFastHLine(left, y + row_h - 1, box.w - 24, TFT_BLACK);
            list_focus::draw(M5.Display, left, y, row_h, option == _source_menu_focus);
            const auto label = app_status_bar::fit(name, box.w - 69, px);
            system_font::draw_left_sized(M5.Display, label, left + list_focus::text_inset(),
                system_font::centered_y(label, y + row_h / 2, px), px);
            if (option ? _source_filter.id == _online_sources[option - 1].id : _source_filter.id.empty())
                M5.Display.fillCircle(box.x + box.w - 24, y + row_h / 2, 5, TFT_BLACK);
        }
    }

    void open_source_menu()
    {
        if (_news_load && _news_load->kind == NewsLoadKind::Detail) return;
        const auto selected = std::find_if(_online_sources.begin(), _online_sources.end(),
            [&](const auto &source) { return source.id == _source_filter.id; });
        _source_menu_focus = selected == _online_sources.end() ? 0 :
                             1 + (int)(selected - _online_sources.begin());
        _source_menu_scroll = std::max(0, _source_menu_focus - source_menu_visible());
        _source_menu_open = true;
        redraw_list();
    }

    void choose_source(int option)
    {
        _source_menu_open = false;
        RssOnlineSource source = option ? _online_sources[option - 1] : RssOnlineSource{};
        if (source.id == _source_filter.id) {
            redraw_list();
            return;
        }

        if (_source_filter.id.empty()) {
            _all_items = {std::move(g_items), std::move(_news_cursor), g_focus, g_scroll, _news_brief};
        }
        _source_filter = std::move(source);
        if (_source_filter.id.empty()) {
            g_items = std::move(_all_items.items);
            _news_cursor = std::move(_all_items.cursor);
            g_focus = _all_items.focus;
            g_scroll = _all_items.scroll;
            _news_brief = _all_items.brief;
            _all_items = {};
            clamp_scroll();
        } else {
            g_items.clear();
            _news_cursor.clear();
            g_focus = g_scroll = 0;
            _news_brief = false;
        }

        // Finish any old request without applying its result to this list.
        _discard_news_load = bool(_news_load);
        _source_list_pending = !_news_brief;
        _news_article.reset();
        _news_error_until = 0;
        g_status.clear();
        if (_source_list_pending && !_news_load) start_news_load(NewsLoadKind::Open);
        else redraw_list();
    }

    bool source_menu_key(int key)
    {
        if (key == APP_KEY_BACK || key == APP_KEY_EXTRA) {
            _source_menu_open = false;
            redraw_list();
        } else if (key == APP_KEY_OK) {
            choose_source(_source_menu_focus);
        } else if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            _source_menu_focus = std::clamp(_source_menu_focus + (key == APP_KEY_DOWN ? 1 : -1),
                                            0, (int)_online_sources.size());
            if (_source_menu_focus > 0) {
                const int end = _source_menu_scroll + source_menu_visible();
                if (_source_menu_focus <= _source_menu_scroll) _source_menu_scroll = _source_menu_focus - 1;
                else if (_source_menu_focus > end) _source_menu_scroll += _source_menu_focus - end;
            }
            redraw_list();
        }
        return true;
    }

    bool source_menu_touch(const TouchEvent &event)
    {
        if (event.type == TouchEventType::Back) return source_menu_key(APP_KEY_BACK);
        const auto box = source_menu_rect();
        if (event.type == TouchEventType::Tap) {
            if (!box.contains(event.x, event.y)) return source_menu_key(APP_KEY_BACK);
            const int row = (event.y - box.y) / source_menu_row_height();
            choose_source(row ? row + _source_menu_scroll : 0);
        } else if (event.type == TouchEventType::SwipeUp || event.type == TouchEventType::SwipeDown) {
            const int visible = source_menu_visible();
            _source_menu_scroll = std::clamp(_source_menu_scroll +
                (event.type == TouchEventType::SwipeUp ? visible : -visible),
                0, std::max(0, (int)_online_sources.size() - visible));
            _source_menu_focus = 0;
            redraw_list();
        }
        return true;
    }

    void open_feed()
    {
        if (_news_load || _image_load_busy) return;
        if (g_focus < 0 || g_focus >= (int)visible_feeds().size()) return;
        _feed_focus = g_focus;
        _feed_scroll = g_scroll;
        _network_ok = wifi_setting_is_connected();
        if (!_network_ok) {
            M5.Display.waitDisplay();
            _network_ok = connect_network();
        }
        if (!_network_ok) {
            draw_status(ui_locale::text(ui_locale::TextId::RssWifi),
                        network_hint(true));
            vTaskDelay(pdMS_TO_TICKS(1200));
            redraw_list();
            return;
        }
        const auto &feed = visible_feeds()[g_focus];
        _current_feed_title = feed.title;
        _current_feed_url = feed.url;
        _all_items_feed = _online && g_focus == 0;
        _source_filter = {};
        _all_items = {};
        _source_menu_open = false;
        _news_cursor.clear();
        _news_article.reset();
        _news_brief = false;
        g_items.clear();
        g_focus = g_scroll = 0;
        _view = View::Items;
        start_news_load(NewsLoadKind::Open);
    }

    static bool same_news_item(const RssItem &a, const RssItem &b)
    {
        if (!a.guid.empty() && !b.guid.empty()) return a.guid == b.guid;
        if (!a.link.empty() && !b.link.empty()) return a.link == b.link;
        return a.title == b.title && a.date == b.date;
    }

    void draw_news_header()
    {
        const auto previous = M5.Display.getEpdMode();
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        draw_topbar(status_title());
        M5.Display.display(0, 0, M5.Display.width(), TOP_H);
        M5.Display.endWrite();
        M5.Display.setEpdMode(previous);
    }

    static void news_load_task(void *argument)
    {
        auto *handle = static_cast<std::shared_ptr<NewsLoad> *>(argument);
        auto job = std::move(*handle);
        delete handle;
        std::string xml;
        if (job->kind == NewsLoadKind::Catalog) {
            job->status = rss_online_request(job->online, "/v1/catalog", xml);
            job->ok = job->status == 200 &&
                rss_catalog_feeds(job->online, xml, &job->categories, &job->sources);
        } else if (job->kind == NewsLoadKind::AddSource) {
            job->status = rss_online_request(job->online, "/v1/sources", xml, &job->url);
            std::string_view result;
            job->ok = (job->status == 200 || job->status == 201) &&
                app_json::member(xml, "ok", &result) && result == "true";
            if (job->ok) remember_online_source(job->sources, xml);
        } else if (fetch_url(job->url, &xml)) {
            const bool managed = rss_http::mypaper_keyed_url(job->url);
            job->brief = managed && extract_tag(xml, "mypaper:brief") == "1";
            const bool has_items = parse_rss_items(xml, &job->items);
            job->ok = has_items || job->brief;
            if (job->brief) {
                job->cursor = extract_tag(xml, "mypaper:nextCursor");
                if (!job->cursor.empty() && !rss_http::valid_cursor(job->cursor)) job->ok = false;
                for (const auto &item : job->items) {
                    if (item.guid.size() != 32 || !rss_http::lowercase_hex(item.guid, 0, 32)) {
                        job->ok = false;
                        break;
                    }
                }
            }
        }
        // Release heap-heavy temporaries before waking the UI or deleting the task.
        std::string().swap(xml);
        const bool external_stack = job->external_stack;
        job->finished.store(true, std::memory_order_release);
        job.reset();
        if (external_stack) vTaskDeleteWithCaps(nullptr);
        else vTaskDelete(nullptr);
    }

    void start_news_load(NewsLoadKind kind)
    {
        if (_news_load || _current_feed_url.empty()) return;
        _source_list_pending = false;
        auto job = std::make_shared<NewsLoad>(kind);
        job->url = _current_feed_url;
        if (_all_items_feed && !_source_filter.id.empty()) {
            // The catalog supplies the key and the ID for this same NAS.
            job->url = _current_feed_url.substr(0, _current_feed_url.rfind('/') + 1) +
                "source-" + _source_filter.id + ".xml";
        }
        if (rss_http::mypaper_keyed_url(job->url)) {
            job->image_mode = load_rss_online_config().image_mode;
            job->url = rss_http::with_query_parameter(job->url, "images",
                job->image_mode == RssImageMode::Source ? "source" : "nas");
            job->url = rss_http::with_query_parameter(job->url, "format",
                job->image_mode == RssImageMode::NasGray4 ? "gray4" : "jpg");
        }
        if (kind == NewsLoadKind::Detail) {
            job->url = rss_http::with_query_parameter(job->url, "article", g_items[g_focus].guid);
        } else if (rss_http::mypaper_keyed_url(job->url)) {
            job->url = rss_http::with_query_parameter(job->url, "brief", "1");
            if (kind == NewsLoadKind::More)
                job->url = rss_http::with_query_parameter(job->url, "cursor", _news_cursor);
        }
        _news_load = job;
        _discard_news_load = false;
        _news_error_until = 0;
        g_status.clear();
        if (kind == NewsLoadKind::Open && _all_items_feed)
            redraw_list();
        else if (kind == NewsLoadKind::Open)
            draw_status(_current_feed_title.c_str(), ui_locale::text(ui_locale::TextId::Fetching));
        else
            draw_news_header();
        launch_news_job(job);
    }

    void start_online_load(NewsLoadKind kind, std::string url = {})
    {
        using ui_locale::TextId;
        auto config = load_rss_online_config();
        if (_news_load) return;
        if (!config.ready()) {
            _online_feeds.clear();
            g_status = ui_locale::text(TextId::RssConfigureOnline);
            redraw_list();
            return;
        }
        auto job = std::make_shared<NewsLoad>(kind);
        job->url = std::move(url);
        job->online = std::move(config);
        g_status = ui_locale::text(TextId::Fetching);
        _news_load = job;
        redraw_list();
        launch_news_job(job);
    }

    static void launch_news_job(const std::shared_ptr<NewsLoad> &job)
    {
        // Avoid starting cellular/TLS traffic while the screen's power rails ramp up.
        M5.Display.waitDisplay();
        auto *handle = new (std::nothrow) std::shared_ptr<NewsLoad>(job);
        if (handle) {
            if (xTaskCreatePinnedToCoreWithCaps(news_load_task, "rss_feed", 8192, handle, 3,
                    nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) return;
            job->external_stack = false;
            if (xTaskCreatePinnedToCore(news_load_task, "rss_feed", 8192, handle, 3,
                    nullptr, 0) == pdPASS) return;
            delete handle;
        }
        job->finished.store(true, std::memory_order_release);
    }

    void poll_news_load()
    {
        if (!_news_load || !_news_load->finished.load(std::memory_order_acquire)) return;
        auto loaded = std::move(_news_load);
        if (loaded->kind == NewsLoadKind::Catalog || loaded->kind == NewsLoadKind::AddSource) {
            using ui_locale::TextId;
            const bool catalog = loaded->kind == NewsLoadKind::Catalog;
            if (catalog && loaded->ok) {
                _online_feeds = std::move(loaded->categories);
                _online_sources = std::move(loaded->sources);
            } else if (loaded->ok && !loaded->sources.empty()) {
                auto &source = loaded->sources.front();
                if (std::none_of(_online_sources.begin(), _online_sources.end(),
                        [&](const auto &entry) { return entry.id == source.id; }))
                    _online_sources.push_back(std::move(source));
            }
            TextId message = TextId::FetchParseFailed;
            if (loaded->ok) message = TextId::FeedSaved;
            else if (loaded->status == 401) message = TextId::RssOnlineUnauthorized;
            else if (!catalog && loaded->status == 422) message = TextId::RssOnlineSourceRejected;
            else if (!catalog && loaded->status == 503) message = TextId::RssOnlineSourceBusy;
            if (_view != View::Feeds || !_online) {
                if (!catalog) _online_notification = ui_locale::text(message);
                return;
            }
            g_status = catalog && loaded->ok ? std::move(_online_notification) : ui_locale::text(message);
            _online_notification.clear();
            clamp_scroll();
            redraw_list();
            return;
        }
        if (_discard_news_load || _view != View::Items) return;
        bool redraw = loaded->kind == NewsLoadKind::Open;
        if (loaded->kind == NewsLoadKind::Detail) {
            loaded->ok = loaded->ok && !loaded->brief && loaded->items.size() == 1 &&
                loaded->items.front().guid == g_items[g_focus].guid;
            if (loaded->ok) {
                _news_article = std::make_unique<RssItem>(std::move(loaded->items.front()));
                _news_article_mode = loaded->image_mode;
                show_item();
                return;
            }
        } else if (loaded->kind == NewsLoadKind::More) {
            loaded->ok = loaded->ok && loaded->brief;
            if (loaded->ok) {
                _news_cursor = loaded->cursor == _news_cursor ? std::string{} : std::move(loaded->cursor);
                const int previous_count = item_count();
                for (auto &item : loaded->items) {
                    if (std::none_of(g_items.begin(), g_items.end(), [&](const RssItem &current) {
                            return same_news_item(current, item);
                        })) g_items.push_back(std::move(item));
                }
                if (item_count() > previous_count) {
                    g_scroll += visible_rows();
                    if (!_source_filter.id.empty()) g_focus = previous_count;
                    clamp_scroll();
                    redraw = true;
                }
            }
        } else if (loaded->ok) {
            const bool same_rows = !loaded->items.empty() && loaded->items.size() <= g_items.size() &&
                std::equal(loaded->items.begin(), loaded->items.end(), g_items.begin(),
                    [](const RssItem &a, const RssItem &b) {
                        return same_news_item(a, b) && a.title == b.title && a.date == b.date &&
                            a.source == b.source && a.link == b.link;
                    });
            // When the leading rows are unchanged, keep already-loaded older pages.
            if (_news_brief && loaded->brief && same_rows) {
                if (g_items.size() == loaded->items.size()) _news_cursor = std::move(loaded->cursor);
            } else {
                redraw = redraw || !same_rows || g_items.size() != loaded->items.size();
                g_items.swap(loaded->items);
                g_focus = g_scroll = 0;
                _news_cursor = std::move(loaded->cursor);
                _news_brief = loaded->brief;
                _news_article.reset();
            }
        }
        if (!loaded->ok) {
            g_status = ui_locale::text(ui_locale::TextId::FetchParseFailed);
            _news_error_until = esp_timer_get_time() + 2500000;
            redraw = redraw || item_count() == 0;
        }
        if (redraw) redraw_list();
        else draw_news_header();
    }

    void load_items(const std::string &url)
    {
        g_items.clear();
        g_focus = 0;
        g_scroll = 0;
        if (!_network_ok) {
            redraw_list();
            return;
        }
        draw_status(status_title(), ui_locale::text(ui_locale::TextId::Fetching));
        // The status frame must be physically complete before DNS/HTTP starts.
        // RNDIS data activity and an EPD full refresh otherwise overlap on the
        // board supply and have been observed to reset the ML307A.
        M5.Display.waitDisplay();
        std::string response;
        bool ok = false;
        if (bing_wallpaper_mode()) {
            ok = fetch_url("https://www.bing.com/HPImageArchive.aspx?format=js&idx=0&n=8&mkt=zh-CN", &response) &&
                 parse_bing_wallpaper_items(response, &g_items);
        }
        if (!ok) ok = fetch_url(url, &response) && parse_rss_items(response, &g_items);
        if (!ok) {
            g_status = ui_locale::text(ui_locale::TextId::FetchParseFailed);
        } else {
            g_status.clear();
        }
        redraw_list();
    }

    const RssItem &selected_article() const
    {
        const RssItem &item = g_items[g_focus];
        if (_news_article && item.guid == _news_article->guid) return *_news_article;
        return item;
    }

    void open_item()
    {
        if (item_count() == 0 || g_focus < 0 || g_focus >= (int)g_items.size()) return;
        if (_news_brief && (!_news_article || _news_article->guid != g_items[g_focus].guid ||
                            _news_article_mode != load_rss_online_config().image_mode)) {
            start_news_load(NewsLoadKind::Detail);
            return;
        }
        show_item();
    }

    bool has_article_translation() const
    {
        return !_translated_article_title.empty() || !_article_translations.empty();
    }

    void clear_article_translation()
    {
        _translated_article_title.clear();
        _article_translations.clear();
    }

    void apply_article_translation(const std::vector<ArticleTextRange> &ranges, bool includes_title,
                                   std::vector<std::string> sections)
    {
        const size_t body_start = includes_title ? 1 : 0;
        if (sections.size() != body_start + ranges.size()) return;
        clear_article_translation();
        if (includes_title) _translated_article_title = std::move(sections.front());
        _article_translations.reserve(ranges.size());
        for (size_t i = 0; i < ranges.size(); ++i) {
            _article_translations.push_back({ranges[i], std::move(sections[body_start + i])});
        }
        g_page = 0;
    }

    void translate_article()
    {
        if (g_focus < 0 || g_focus >= static_cast<int>(g_items.size())) return;
        _selection.dismiss(false);
        _auto_page.reset();
        if (has_article_translation()) {
            clear_article_translation();
            rebuild_article_lines(true);
            draw_article();
            return;
        }

        const auto &article = selected_article();
        const auto title = trim_copy(article.title);
        const bool includes_title = !title.empty();
        std::vector<std::string> sections;
        if (includes_title) sections.push_back(title);
        std::vector<ArticleTextRange> ranges;
        for (size_t i = 0; i < _article_body.size();) {
            if (_article_body[i].type != EpubContentBlockType::Text) {
                ++i;
                continue;
            }
            const size_t first = i;
            std::string section = _article_body[i++].text;
            constexpr size_t section_bytes = 1400;
            while (i < _article_body.size() && _article_body[i].type == EpubContentBlockType::Text &&
                   !_article_body[i].heading &&
                   section.size() + _article_body[i].text.size() + 2 <= section_bytes) {
                if (!section.empty()) section += "\n\n";
                section += _article_body[i++].text;
            }
            if (section.find_first_not_of(" \t\r\n") != std::string::npos) {
                ranges.push_back({first, i});
                sections.push_back(std::move(section));
            }
        }
        if (ranges.empty()) {
            const auto plain = normalize_article_text(article.text);
            if (!plain.empty()) {
                ranges.push_back({_article_body.size(), _article_body.size()});
                sections.push_back(plain);
            }
        }
        if (_image_load_busy) _cancel_image_load = true;
        const auto generation = _article_generation;
        launch_reader_translation(std::move(sections),
            [this, ranges = std::move(ranges), includes_title, generation](std::vector<std::string> results) {
                if (_view == View::Article && generation == _article_generation) {
                    apply_article_translation(ranges, includes_title, std::move(results));
                }
            });
    }

    void show_item()
    {
        clear_article_translation();
        if (_image_load_busy) _cancel_image_load = true;
        ++_article_generation;
        const auto &article = selected_article();
        const auto &listing_source = g_items[g_focus].source;
        _article_source = article.source.empty() && !listing_source.empty() ?
            listing_source : news_source(article);
        parse_article_body(article);
        if (bing_wallpaper_mode() || reader_style_get(ReaderProfile::Rss).show_images) {
            prepare_article_image_placeholders(article);
        } else {
            clear_article_images();
            _pending_image_refs.clear();
        }
        if (!bing_wallpaper_mode()) rebuild_article_lines(true);
        _view = View::Article;
        // The activity loop starts the image task once the first scan ends.
        draw_article();
    }

    void clear_article_images()
    {
        g_article_images.clear();
    }

    static int content_width(const ReaderStyle &style)
    {
        return std::max(100, (int)M5.Display.width() - style.margin_left - style.margin_right);
    }

    int content_height(const ReaderStyle &style) const
    {
        return M5.Display.height() - article_header_height() - style.margin_top -
            std::max(style.margin_bottom, ARTICLE_FOOTER_H);
    }

    void rebuild_article_lines(bool reset_page)
    {
        invalidate_article_frame();
        if (g_focus < 0 || g_focus >= (int)g_items.size()) return;
        const RssItem &item = selected_article();
        if (!reader_style_get(ReaderProfile::Rss).show_images) {
            clear_article_images();
            _pending_image_refs.clear();
        }
        ReaderTextStyle ts;
        ts.font_path = reader_font_path(ReaderProfile::Rss);
        ReaderStyle rs = reader_style_get(ReaderProfile::Rss);
        ts.font_size = rs.font_size;
        ts.line_spacing = rs.line_spacing;
        ts.letter_spacing = rs.letter_spacing;
        reader_text_renderer().begin(ts);
        using document_layout::Block;
        using document_layout::BlockType;
        using Blocks = std::vector<Block>;
        Blocks blocks;
        uint64_t content_position = 0;
        auto append_paragraphs = [&](Blocks &destination, const std::string &text,
                                     bool heading, int final_gap, bool allow_indent) {
            const size_t first_block = destination.size();
            size_t start = 0;
            while (start <= text.size()) {
                size_t end = text.find('\n', start);
                if (end == std::string::npos) end = text.size();
                auto paragraph = trim_copy(text.substr(start, end - start));
                if (!paragraph.empty()) {
                    Block block;
                    block.text = std::move(paragraph);
                    block.content_position = content_position + start;
                    block.blank_after = 0;
                    block.heading = heading;
                    block.heading_level = heading ? 1 : 0;
                    block.allow_first_line_indent = !heading && allow_indent;
                    block.paragraph_spacing_after = !heading && allow_indent;
                    destination.push_back(std::move(block));
                }
                if (end == text.size()) break;
                start = end + 1;
            }
            if (destination.size() > first_block) destination.back().blank_after = final_gap;
            content_position += text.size() + 1;
        };
        auto append_image = [&](const ArticleImage &image) {
            Block block;
            block.type = BlockType::Image;
            block.resource = image.url;
            block.content_position = content_position++;
            block.blank_after = 0;
            blocks.push_back(std::move(block));
        };
        auto append_text = [&](Blocks &destination, std::string text, const EpubContentBlock *source,
                               bool preserve_inline_styles) {
            Block block;
            block.text = std::move(text);
            block.content_position = content_position;
            content_position += block.text.size() + 1;
            if (source) {
                block.blank_before = source->blank_before;
                block.blank_after = source->blank_after;
                block.heading = source->heading;
                block.heading_level = source->heading_level;
                block.alignment = source->alignment;
                if (preserve_inline_styles) block.styles = source->styles;
            }
            if (block.heading && block.alignment == ParagraphAlignment::Automatic) {
                block.alignment = ParagraphAlignment::Start;
            }
            block.allow_first_line_indent = !block.heading;
            block.paragraph_spacing_after = !block.heading;
            destination.push_back(std::move(block));
        };
        auto append_original = [&](size_t first, size_t end) {
            for (; first < end; ++first) {
                const auto &body = _article_body[first];
                if (body.type == EpubContentBlockType::Image) {
                    const auto image = std::find_if(g_article_images.begin(), g_article_images.end(),
                        [&](const auto &entry) { return entry.source_url == body.href; });
                    if (image != g_article_images.end()) append_image(*image);
                } else if (body.type == EpubContentBlockType::Text) {
                    append_text(blocks, body.text, &body, true);
                } else if (body.type == EpubContentBlockType::HorizontalRule) {
                    Block block;
                    block.type = BlockType::HorizontalRule;
                    block.content_position = content_position++;
                    blocks.push_back(std::move(block));
                }
            }
        };
        auto append_translation = [&](Blocks &destination, const ArticleTranslation &group) {
            const EpubContentBlock *source = group.range.first < group.range.end
                ? &_article_body[group.range.first] : nullptr;
            for (size_t start = 0; start < group.text.size();) {
                size_t end = group.text.find('\n', start);
                if (end == std::string::npos) end = group.text.size();
                auto line = trim_copy(group.text.substr(start, end - start));
                if (!line.empty()) {
                    append_text(destination, std::move(line), source, false);
                    source = nullptr;
                }
                start = end + 1;
            }
        };

        auto append_enclosures = [&] {
            // Enclosures precede the article. Inline images retain their source position.
            for (const auto &image : g_article_images) {
                if (std::none_of(_article_body.begin(), _article_body.end(), [&](const auto &body) {
                        return body.type == EpubContentBlockType::Image && body.href == image.source_url;
                    })) append_image(image);
            }
        };
        const auto date = beijing_date(item.date);
        const auto &title = _translated_article_title.empty() ? item.title : _translated_article_title;

        int line_height = reader_text_renderer().lineHeight();
        if (line_height <= 0) line_height = 48;
        document_layout::Options options;
        options.content_width = content_width(rs);
        options.content_height = std::max(line_height, content_height(rs));
        options.line_height = line_height;
        int fullwidth_advance = reader_text_renderer().measureFullwidthCellForLayout();
        options.first_line_indent = fullwidth_advance * rs.first_line_indent;
        options.paragraph_spacing_percent = rs.paragraph_spacing * 10;
        options.layout_paragraph = [](void *context, const std::string &text, int width, int indent) {
            return static_cast<TextRenderer *>(context)->layoutUtf8Paragraph(text, width, indent);
        };
        options.layout_styled_paragraph = [](void *context, const std::string &text,
            const std::vector<inline_style::Span> &styles, int width, int indent) {
            return static_cast<TextRenderer *>(context)->layoutUtf8ParagraphStyled(text, styles, width, indent);
        };
        options.text_context = &reader_text_renderer();
        options.resolve_image = [](void *, const std::string &resource,
                                   document_layout::ImageInfo *info) {
            if (!info) return false;
            for (const auto &image : g_article_images) {
                if (image.url == resource && image.layout_width > 0 && image.layout_height > 0) {
                    info->width = image.layout_width;
                    info->height = image.layout_height;
                    return true;
                }
            }
            return false;
        };
        const bool was_comparing = !_comparison_starts.empty();
        const bool compare = has_article_translation() &&
            reader_translation::load_preferences().display_mode == reader_translation::DisplayMode::TopBottom;
        _comparison_starts.clear();
        if (compare) {
            constexpr int pane_gap = 22;
            const int pane_height = std::max(1, (content_height(rs) - pane_gap) / 2);
            const int top = article_header_height() + rs.margin_top;
            _comparison_divider_y = top + pane_height + pane_gap / 2;
            _comparison_translation_y = top + pane_height + pane_gap;
            options.content_height = pane_height;

            Blocks translated;
            append_paragraphs(blocks, item.title, true, 0, false);
            append_paragraphs(translated, title, true, 0, false);
            align_comparison_titles(blocks, translated, options);
            append_paragraphs(blocks, date, false, 1, false);
            append_paragraphs(translated, date, false, 1, false);
            append_enclosures();

            // Each group owns both versions of the same passage. Advance to the next group
            // together, even if the text on one side takes more pages to fit.
            g_article_pages.clear();
            if (_article_translations.empty()) {
                append_original(0, _article_body.size());
                append_comparison_pages(document_layout::paginate(blocks, options),
                                        document_layout::paginate(translated, options));
            }
            size_t index = 0;
            for (size_t group_index = 0; group_index < _article_translations.size(); ++group_index) {
                const auto &group = _article_translations[group_index];
                const bool last = group_index + 1 == _article_translations.size();
                const size_t end = last ? _article_body.size() : group.range.end;
                append_original(index, end);
                if (group.range.first == group.range.end) {
                    append_paragraphs(blocks, normalize_article_text(item.text), false, 1, true);
                }
                append_translation(translated, group);
                append_comparison_pages(document_layout::paginate(blocks, options),
                                        document_layout::paginate(translated, options));
                blocks.clear();
                translated.clear();
                index = end;
            }
        } else {
            append_paragraphs(blocks, title, true, 0, false);
            append_paragraphs(blocks, date, false, 1, false);
            append_enclosures();
            if (_article_translations.empty()) {
                append_original(0, _article_body.size());
                if (std::none_of(_article_body.begin(), _article_body.end(), [](const auto &body) {
                        return body.type == EpubContentBlockType::Text;
                    })) {
                    const auto &body = item.text.empty() ? item.link : item.text;
                    append_paragraphs(blocks, normalize_article_text(body), false, 1, true);
                }
            } else {
                size_t index = 0;
                for (const auto &group : _article_translations) {
                    append_original(index, group.range.first);
                    append_translation(blocks, group);
                    index = group.range.end;
                }
                append_original(index, _article_body.size());
            }
            g_article_pages = document_layout::paginate(blocks, options);
        }

        const int pages = article_page_count();
        if (reset_page || was_comparing != compare) g_page = 0;
        else if (g_page >= pages) g_page = pages - 1;
        ESP_LOGI(TAG, "article layout pages=%d images=%u comparison=%d",
                 pages, (unsigned)g_article_images.size(), compare ? 1 : 0);
    }

    static void align_comparison_titles(std::vector<document_layout::Block> &original,
                                        std::vector<document_layout::Block> &translation,
                                        const document_layout::Options &options)
    {
        if (original.empty() || translation.empty()) return;
        const auto title_lines = [&](const auto &blocks) {
            int lines = 0;
            for (const auto &block : blocks) {
                lines += static_cast<int>(
                    options.layout_paragraph(options.text_context, block.text, options.content_width, 0).size());
            }
            return lines;
        };
        const int difference = title_lines(original) - title_lines(translation);
        if (difference > 0) translation.back().blank_after += difference;
        else if (difference < 0) original.back().blank_after -= difference;
    }

    void append_comparison_pages(document_layout::Pages original, document_layout::Pages translation)
    {
        const size_t count = std::max(original.size(), translation.size());
        for (size_t i = 0; i < count; ++i) {
            document_layout::Page page;
            if (i < original.size()) page = std::move(original[i]);
            _comparison_starts.push_back(page.size());
            if (i < translation.size()) {
                auto &translated = translation[i];
                page.reserve(page.size() + translated.size());
                for (auto &part : translated) page.push_back(std::move(part));
            }
            g_article_pages.push_back(std::move(page));
        }
    }

    bool bing_wallpaper_mode() const
    {
        return _entry == Entry::BingWallpaper;
    }

#if CONFIG_IDF_TARGET_ESP32S31
    void stop_wallpaper_motion()
    {
        _wallpaper_accel.stop();
        _wallpaper_accel_attempted = false;
        _wallpaper_candidate = mypaper::board::s31::GravityOrientation::Unknown;
        _wallpaper_sample_us = 0;
    }

    bool set_wallpaper_rotation(int turn)
    {
        const uint8_t rotation = ((_wallpaper_base_rotation + turn) & 3) |
                                 (_wallpaper_base_rotation & 4);
        if (M5.Display.getRotation() == rotation) return false;
        M5.Display.waitDisplay();
        M5.Display.setRotation(rotation);
        touch_input_cancel_until_release();
        return true;
    }

    void leave_wallpaper_view()
    {
        stop_wallpaper_motion();
        _wallpaper_manual_orientation = false;
        set_wallpaper_rotation(0);
    }

    bool poll_wallpaper_orientation()
    {
        using namespace mypaper::board::s31;
        if (!bing_wallpaper_mode() || _view != View::Article || _wallpaper_manual_orientation)
            return false;
        if (_confirm_wallpaper_save || touch_input_contact().down) {
            _wallpaper_candidate = GravityOrientation::Unknown;
            return false;
        }
        constexpr int64_t sample_interval_us = 200000;
        constexpr int64_t stable_us = 800000;
        const int64_t now = esp_timer_get_time();
        const int64_t interval = now - _wallpaper_sample_us;
        if (interval < sample_interval_us || M5.Display.displayBusy()) return false;
        if (interval > 2 * sample_interval_us) _wallpaper_candidate = GravityOrientation::Unknown;
        _wallpaper_sample_us = now;
        if (!_wallpaper_accel_attempted) {
            _wallpaper_accel_attempted = true;
            _wallpaper_accel.start();
            return false;
        }
        GravitySample sample;
        const auto candidate = _wallpaper_accel.read(sample)
            ? gravity_orientation(sample) : GravityOrientation::Unknown;
        if (candidate != _wallpaper_candidate) {
            _wallpaper_candidate = candidate;
            _wallpaper_candidate_us = now;
            return false;
        }
        if (candidate == GravityOrientation::Unknown || now - _wallpaper_candidate_us < stable_us ||
            !set_wallpaper_rotation(static_cast<int>(candidate))) return false;
        ESP_LOGI(TAG, "Bing wallpaper rotation=%u gravity=%d,%d,%d mg",
                 unsigned(M5.Display.getRotation()), sample.x, sample.y, sample.z);
        draw_article();
        return true;
    }
#endif

    void draw_bing_wallpaper()
    {
        if (g_article_images.empty() || g_article_images.front().path.empty()) {
            const bool fetching = _image_result_queue && !_pending_image_refs.empty();
            draw_status(g_items[g_focus].title.c_str(), ui_locale::text(fetching
                ? ui_locale::TextId::Fetching : ui_locale::TextId::FetchParseFailed));
            return;
        }
        const ArticleImage &image = g_article_images.front();

        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_quality);
        M5.Display.fillScreen(TFT_WHITE);

        int screen_w = M5.Display.width();
        int screen_h = M5.Display.height();
        const int content_h = std::max(1, screen_h - ARTICLE_TOP_H);
        const int line_h = std::max(1, system_font::line_height());
        const int caption_gap = screen_w > screen_h ? 16 : 24;
        const int max_caption_lines = std::max(0, (content_h / 2 - caption_gap) / line_h);
        const auto &item = g_items[g_focus];
        const auto caption = wrap_text_lines(item.body_html.empty() ? item.text : strip_html(item.body_html),
                                             screen_w - 4 * PAD, max_caption_lines);
        const int caption_h = caption.empty() ? 0 : caption_gap + static_cast<int>(caption.size()) * line_h;
        const int image_h = content_h - caption_h;
        // Fit the full image and center it together with the caption.
        float scale = std::min((float)screen_w / (float)image.width,
                               (float)image_h / (float)image.height);
        if (scale <= 0.0f) scale = 1.0f;
        int draw_w = std::max(1, (int)((float)image.width * scale + 0.5f));
        int draw_h = std::max(1, (int)((float)image.height * scale + 0.5f));
        int x = std::max(0, (screen_w - draw_w) / 2);
        int y = ARTICLE_TOP_H + std::max(0, (content_h - draw_h - caption_h) / 2);

        bool ok = draw_article_image_file(M5.Display, image, x, y,
                                          draw_w, draw_h, scale);
        ESP_LOGI(TAG, "Bing wallpaper draw src=%dx%d screen=%dx%d draw=%dx%d scale=%.3f ok=%d",
                 image.width, image.height, screen_w, screen_h, draw_w, draw_h,
                 (double)scale, ok ? 1 : 0);
        if (!ok) {
            M5.Display.fillScreen(TFT_WHITE);
            M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
            system_font::draw_center(M5.Display,
                                     ui_locale::text(ui_locale::TextId::ImageDecodeFailed),
                                     screen_w / 2,
                                     screen_h / 2 - 18);
        } else {
            int caption_y = y + draw_h + caption_gap;
            for (const auto &line : caption) {
                system_font::draw_center(M5.Display, line, screen_w / 2, caption_y, TFT_BLACK);
                caption_y += line_h;
            }
        }
        draw_topbar(status_title());
        if (_confirm_wallpaper_save) draw_wallpaper_save_dialog();
        M5.Display.display();
        M5.Display.endWrite();
    }

    void draw_wallpaper_save_dialog()
    {
        int screen_w = M5.Display.width();
        int screen_h = M5.Display.height();
        int box_w = std::min(screen_w - 48, 620);
        int box_h = 230;
        int x = (screen_w - box_w) / 2;
        int y = (screen_h - box_h) / 2;
        int btn_h = 62;
        int gap = 18;
        int btn_w = (box_w - 48 - gap) / 2;
        int by = y + box_h - btn_h - 22;
        int bx0 = x + 24;
        int bx1 = bx0 + btn_w + gap;

        M5.Display.fillRoundRect(x, y, box_w, box_h, 6, TFT_WHITE);
        M5.Display.drawRoundRect(x, y, box_w, box_h, 6, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::SaveWallpaper), screen_w / 2, y + 18, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::SaveToImagesHint), screen_w / 2, y + 72, TFT_BLACK);

        M5.Display.fillRoundRect(bx0, by, btn_w, btn_h, 6,
                                 _wallpaper_save_choice == 0 ? TFT_BLACK : TFT_WHITE);
        M5.Display.drawRoundRect(bx0, by, btn_w, btn_h, 6, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::Cancel), bx0 + btn_w / 2, by + 9,
                                 _wallpaper_save_choice == 0 ? TFT_WHITE : TFT_BLACK);

        M5.Display.fillRoundRect(bx1, by, btn_w, btn_h, 6,
                                 _wallpaper_save_choice == 1 ? TFT_BLACK : TFT_WHITE);
        M5.Display.drawRoundRect(bx1, by, btn_w, btn_h, 6, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::Save), bx1 + btn_w / 2, by + 9,
                                 _wallpaper_save_choice == 1 ? TFT_WHITE : TFT_BLACK);
    }

    int wallpaper_save_choice_at(int tx, int ty) const
    {
        int screen_w = M5.Display.width();
        int screen_h = M5.Display.height();
        int box_w = std::min(screen_w - 48, 620);
        int box_h = 230;
        int x = (screen_w - box_w) / 2;
        int y = (screen_h - box_h) / 2;
        int btn_h = 62;
        int gap = 18;
        int btn_w = (box_w - 48 - gap) / 2;
        int by = y + box_h - btn_h - 22;
        int bx0 = x + 24;
        int bx1 = bx0 + btn_w + gap;
        if (ty < by || ty > by + btn_h) return -1;
        if (tx >= bx0 && tx <= bx0 + btn_w) return 0;
        if (tx >= bx1 && tx <= bx1 + btn_w) return 1;
        return -1;
    }

    void begin_wallpaper_save()
    {
        if (g_article_images.empty() || g_article_images.front().path.empty()) return;
        _confirm_wallpaper_save = true;
        _wallpaper_save_choice = 0;
        draw_article();
    }

    void cancel_wallpaper_save()
    {
        _confirm_wallpaper_save = false;
        _wallpaper_save_choice = 0;
        draw_article();
    }

    void confirm_wallpaper_save()
    {
        _confirm_wallpaper_save = false;
        _wallpaper_save_choice = 0;
        save_bing_wallpaper();
    }

    void switch_bing_wallpaper(int delta)
    {
        if (g_items.empty() || delta == 0) return;
        int count = (int)g_items.size();
        g_focus = (g_focus + (delta > 0 ? 1 : count - 1)) % count;
        ensure_focus_visible();
        open_item();
    }

    std::string bing_wallpaper_save_path(const ArticleImage &image) const
    {
        std::string stamp;
        if (g_focus >= 0 && g_focus < (int)g_items.size()) {
            for (char c : g_items[g_focus].date) {
                if (std::isdigit((unsigned char)c)) stamp.push_back(c);
                if (stamp.size() >= 8) break;
            }
        }
        if (stamp.empty()) {
            char hash[16];
            std::snprintf(hash, sizeof(hash), "%08lx", (unsigned long)hash32_string(image.url));
            stamp = hash;
        }
        char hash[16];
        std::snprintf(hash, sizeof(hash), "%08lx", (unsigned long)hash32_string(image.url));
        std::string ext = image.ext.empty() ? ".jpg" : image.ext;
        return std::string(WALLPAPER_SAVE_DIR) + "/bing_" + stamp + "_" + hash + ext;
    }

    bool copy_file(const std::string &src, const std::string &dst)
    {
        FILE *in = std::fopen(src.c_str(), "rb");
        if (!in) return false;
        FILE *out = std::fopen(dst.c_str(), "wb");
        if (!out) {
            std::fclose(in);
            return false;
        }

        char buf[4096];
        bool ok = true;
        while (true) {
            size_t n = std::fread(buf, 1, sizeof(buf), in);
            if (n > 0 && std::fwrite(buf, 1, n, out) != n) {
                ok = false;
                break;
            }
            if (n < sizeof(buf)) {
                if (std::ferror(in)) ok = false;
                break;
            }
        }
        if (std::fclose(out) != 0) ok = false;
        std::fclose(in);
        if (!ok) remove(dst.c_str());
        return ok;
    }

    void save_bing_wallpaper()
    {
        if (g_article_images.empty() || g_article_images.front().path.empty()) return;
        const ArticleImage &image = g_article_images.front();
        mkdir(WALLPAPER_SAVE_DIR, 0775);
        std::string dst = bing_wallpaper_save_path(image);
        bool ok = copy_file(image.path, dst);
        ESP_LOGI(TAG, "save bing wallpaper src=%s dst=%s ok=%d", image.path.c_str(), dst.c_str(), ok ? 1 : 0);
        draw_status(status_title(), ui_locale::text(ok ? ui_locale::TextId::WallpaperSaved
                                                          : ui_locale::TextId::WallpaperSaveFailed));
        vTaskDelay(pdMS_TO_TICKS(900));
        draw_article();
    }

    int article_page_count() const
    {
        if (bing_wallpaper_mode()) return 1;
        return std::max(1, (int)g_article_pages.size());
    }

    bool current_article_page_has_visible_image() const
    {
        if (!reader_style_get(ReaderProfile::Rss).show_images) return false;
        if (g_page < 0 || g_page >= (int)g_article_pages.size()) return false;
        const auto &page = g_article_pages[(size_t)g_page];
        for (const auto &item : page) {
            if (item.type != document_layout::PageItemType::Image) continue;
            for (const auto &image : g_article_images) {
                if (image.url == item.resource && !image.path.empty()) return true;
            }
        }
        return false;
    }

    epd_mode_t select_article_refresh_mode()
    {
        ReaderStyle style = reader_style_get(ReaderProfile::Rss);
        epd_mode_t preferred = reader_epd_mode();
        // Do not bypass image-page Quality handling when HD is selected.
        if (preferred == epd_mode_t::epd_quality) {
            _non_quality_refresh_count = 0;
            _post_image_quality_pending = false;
            return preferred;
        }

        bool image_page = current_article_page_has_visible_image();
        if (image_page) {
            ESP_LOGI(TAG,
                     "force quality refresh: RSS image page=%d/%d reset_count=%d",
                     g_page + 1,
                     article_page_count(),
                     _non_quality_refresh_count);
            _non_quality_refresh_count = 0;
            _post_image_quality_pending = true;
            return epd_mode_t::epd_quality;
        }

        if (_post_image_quality_pending) {
            ESP_LOGI(TAG,
                     "force quality refresh: RSS post-image cleanup page=%d/%d",
                     g_page + 1,
                     article_page_count());
            _non_quality_refresh_count = 0;
            _post_image_quality_pending = false;
            return epd_mode_t::epd_quality;
        }

        int limit = std::min(60, std::max(1, style.full_refresh_pages));
        if (_non_quality_refresh_count + 1 >= limit) {
            ESP_LOGI(TAG,
                     "force quality refresh: RSS interval=%d preferred=%s page=%d/%d",
                     limit,
                     reader_style_refresh_mode_name(style.refresh_mode),
                     g_page + 1,
                     article_page_count());
            _non_quality_refresh_count = 0;
            return epd_mode_t::epd_quality;
        }

        ++_non_quality_refresh_count;
        return preferred;
    }

    void draw_article_content(lgfx::LGFXBase &gfx, int page_index,
                              size_t first = 0, int *cursor = nullptr)
    {
        ReaderStyle rs = reader_style_get(ReaderProfile::Rss);
        int lh = reader_text_renderer().lineHeight();
        if (lh <= 0) lh = 48;
        const int top = article_header_height() + rs.margin_top;
        int y = cursor ? *cursor : top;
        const int content_width = std::max(100, (int)gfx.width() - rs.margin_left - rs.margin_right);
        auto draw_underline = [&](int ux, int uy, int uw, int line_height) {
            ReaderStyle style = reader_style_get(ReaderProfile::Rss);
            if (style.underline_type <= 0 || uw <= 0) return;
            int underline_y = uy + std::max(1, line_height - 5);
            if (style.underline_type == 1) {
                gfx.drawFastHLine(ux, underline_y, uw, TFT_BLACK);
            } else {
                constexpr int dash = 12;
                constexpr int gap = 8;
                for (int dx = 0; dx < uw; dx += dash + gap) {
                    gfx.drawFastHLine(ux + dx, underline_y,
                                             std::min(dash, uw - dx), TFT_BLACK);
                }
            }
        };
        const document_layout::Page *page = nullptr;
        if (page_index >= 0 && page_index < (int)g_article_pages.size()) {
            page = &g_article_pages[(size_t)page_index];
        }
        std::string page_text;
        if (page && !cursor) {
            for (const auto &layout_item : *page) {
                if (layout_item.type == document_layout::PageItemType::Text &&
                    !layout_item.text.empty()) {
                    page_text += layout_item.text;
                    page_text += '\n';
                }
            }
        }
        if (!cursor && !page_text.empty()) reader_text_renderer().preparePage(page_text);

        if (page) {
            const bool compare = static_cast<size_t>(page_index) < _comparison_starts.size();
            const size_t translation_start = compare ? _comparison_starts[page_index] : page->size();
            int32_t clip_x = 0, clip_y = 0, clip_w = 0, clip_h = 0;
            auto clip_pane = [&](bool lower) {
                const int start = lower ? _comparison_translation_y : top;
                const int end = lower ? top + content_height(rs) : _comparison_divider_y;
                const int32_t clipped_y = std::max<int32_t>(clip_y, start);
                gfx.setClipRect(clip_x, clipped_y, clip_w,
                    std::max<int32_t>(0, std::min<int32_t>(clip_y + clip_h, end) - clipped_y));
            };
            if (compare) {
                gfx.getClipRect(&clip_x, &clip_y, &clip_w, &clip_h);
                clip_pane(first >= translation_start);
            }
            CooperativeYield cooperative_yield;
            const size_t end = cursor ? std::min(page->size(), first + 1) : page->size();
            for (size_t i = first; i < end; ++i) {
                cooperative_yield.ifDue();
                if (compare && i == translation_start) {
                    y = _comparison_translation_y;
                    clip_pane(true);
                }
                const auto &layout_item = (*page)[i];
                if (layout_item.type == document_layout::PageItemType::Text) {
                    if (!layout_item.text.empty()) {
                        const int underline_w = layout_item.justify
                                        ? layout_item.width
                                        : reader_text_renderer().measureUtf8Styled(layout_item.text, layout_item.styles);
                        const int text_x = rs.margin_left + layout_item.aligned_offset(underline_w);
                        reader_text_renderer().drawStyledUtf8Line(
                            gfx, layout_item.text, layout_item.styles, text_x, y, TFT_BLACK,
                            layout_item.justify ? layout_item.width : 0, /* stronger_bold */ true);
                        draw_underline(text_x, y, underline_w, layout_item.height);
                    }
                    y += layout_item.height > 0 ? layout_item.height : lh;
                } else if (layout_item.type == document_layout::PageItemType::Space) {
                    y += layout_item.height > 0 ? layout_item.height : lh;
                } else if (layout_item.type == document_layout::PageItemType::HorizontalRule) {
                    int rule_y = y + layout_item.height / 2;
                    int inset = std::max(20, content_width / 8);
                    gfx.drawFastHLine(rs.margin_left + inset, rule_y,
                                             std::max(1, content_width - inset * 2), TFT_BLACK);
                    y += layout_item.height;
                } else if (layout_item.type == document_layout::PageItemType::Image) {
                    const ArticleImage *image = nullptr;
                    for (const auto &candidate : g_article_images) {
                        if (candidate.url == layout_item.resource) {
                            image = &candidate;
                            break;
                        }
                    }
                    if (!image || image->path.empty()) {
                        y += layout_item.height;
                        continue;
                    }
                    int draw_w = 0;
                    int draw_h = 0;
                    float scale = 1;
                    document_layout::fit_image_box(image->width, image->height,
                        layout_item.width, layout_item.height, true, &draw_w, &draw_h, &scale);
                    int x = rs.margin_left + std::max(0, (content_width - draw_w) / 2);
                    int top = y + (layout_item.height - draw_h) / 2;
                    bool ok = draw_article_image_file(gfx, *image, x, top, draw_w, draw_h, scale);
                    if (!ok) {
                        gfx.setTextColor(TFT_BLACK, TFT_WHITE);
                        system_font::draw_center(
                            gfx,
                            ui_locale::text(ui_locale::TextId::ImageDecodeFailed),
                            gfx.width() / 2,
                            y + std::max(0, draw_h / 2 - 18));
                    }
                    y += layout_item.height;
                }
            }
            if (compare) gfx.setClipRect(clip_x, clip_y, clip_w, clip_h);
        }
        if (cursor) *cursor = y;
    }

    void draw_article(int direction = 0)
    {
        _selection.dismiss(false);
        _article_images_need_redraw = false;
        if (direction && _image_load_busy && _image_load_generation == _article_generation &&
            _image_load_page != g_page && !_cancel_image_load && page_has_pending_images(g_page))
            _cancel_image_load = true;
        M5.Display.waitDisplay();
        if (bing_wallpaper_mode()) {
            draw_bing_wallpaper();
            return;
        }
        epd_mode_t mode = select_article_refresh_mode();
        epd_mode_t default_mode = reader_epd_mode();
        M5.Display.startWrite();
        M5.Display.setEpdMode(mode);
        const bool imported = rss_cache_enabled() && (_article_frame.import(M5.Display, uint64_t(g_page + 1)) ||
            _article_frames.import(M5.Display, uint64_t(g_page + 1)));
        if (imported) ESP_LOGI(TAG, "redraw framebuffer hit page=%d", g_page + 1);
        if (!imported) reader_background_draw(M5.Display, M5.Display.width(), M5.Display.height(), ReaderProfile::Rss);
        if (article_header_visible() || _reader_overlay.visible()) draw_topbar(status_title());
        if (!imported) draw_article_content(M5.Display, g_page);
        if (!_comparison_starts.empty()) {
            const auto style = reader_style_get(ReaderProfile::Rss);
            M5.Display.drawFastHLine(style.margin_left, _comparison_divider_y,
                                    content_width(style), TFT_BLACK);
        }
        char pct[24];
        int pages = article_page_count();
        std::snprintf(pct, sizeof(pct), "%d/%d", g_page + 1, pages);
        M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
        system_font::draw_right(M5.Display, pct, M5.Display.width() - 10, M5.Display.height() - 50);
        if (g_page + 1 >= pages) {
            system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::LastPage), M5.Display.width() / 2, M5.Display.height() - 50);
        }
        if (_reader_overlay.visible()) _reader_overlay.draw();
        reader_request_page_animation(_reader_overlay.visible() ? 0 :
            (direction && _swipe_animation ? _swipe_animation : direction), mode, ReaderProfile::Rss);
        M5.Display.display();
        M5.Display.endWrite();
        if (mode != default_mode) M5.Display.setEpdMode(default_mode);
    }

    void select_article_text(int x, int y)
    {
        if (g_page < 0 || static_cast<size_t>(g_page) >= g_article_pages.size()) return;
        const ReaderStyle style = reader_style_get(ReaderProfile::Rss);
        const auto &page = g_article_pages[g_page];
        size_t first = 0;
        size_t stop = page.size();
        int top = article_header_height() + style.margin_top;
        int bottom = top + content_height(style);
        if (static_cast<size_t>(g_page) < _comparison_starts.size()) {
            if (y >= _comparison_translation_y) {
                first = _comparison_starts[g_page];
                top = _comparison_translation_y;
            } else {
                stop = _comparison_starts[g_page];
                bottom = _comparison_divider_y;
            }
        }
        if (y < top || y >= bottom) return;
        auto &renderer = reader_text_renderer();
        const int line_height = renderer.lineHeight() > 0 ? renderer.lineHeight() : 48;
        int row = top;
        CooperativeYield cooperative;
        for (size_t i = first; i < stop && row < bottom; ++i) {
            cooperative.ifDue();
            const auto &item = page[i];
            const bool text_or_space = item.type == document_layout::PageItemType::Text ||
                                       item.type == document_layout::PageItemType::Space;
            const int height = item.height > 0 || !text_or_space ? item.height : line_height;
            if (item.type == document_layout::PageItemType::Text && !item.text.empty()) {
                const int extent = item.justify ? item.width : renderer.measureUtf8Styled(item.text, item.styles);
                _selection.add_line(item.text, item.styles, style.margin_left + item.aligned_offset(extent),
                    row, std::min(height, bottom - row), item.justify ? item.width : 0,
                    false, item.soft_wrap);
            }
            row += height;
        }
        _selection.begin(x, y, true);
    }

    void next_article_page()
    {
        int pages = article_page_count();
        if (g_page + 1 < pages) {
            g_page++;
            draw_article(1);
        }
    }

    void prev_article_page()
    {
        if (g_page > 0) {
            g_page--;
            draw_article(-1);
        }
    }

    bool article_key(int key)
    {
        if (_reader_overlay.visible()) {
            handle_reader_overlay_action(_reader_overlay.on_key(key));
            return true;
        }

        if (_confirm_wallpaper_save) {
            if (key == APP_KEY_BACK || key == APP_KEY_EXTRA) {
                cancel_wallpaper_save();
                return true;
            }
            if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
                _wallpaper_save_choice = 1 - _wallpaper_save_choice;
                draw_article();
                return true;
            }
            if (key == APP_KEY_OK) {
                if (_wallpaper_save_choice == 1) confirm_wallpaper_save();
                else cancel_wallpaper_save();
                return true;
            }
            return true;
        }
        if (key == APP_KEY_BACK) {
            if (_entry == Entry::ExternalArticle) {
                ActivityManager::instance().pop();
                return true;
            }
            if (_image_load_busy) _cancel_image_load = true;
            _article_body.clear();
            clear_article_translation();
            _comparison_starts.clear();
#if CONFIG_IDF_TARGET_ESP32S31
            if (bing_wallpaper_mode()) leave_wallpaper_view();
#endif
            _view = View::Items;
            redraw_list();
            return true;
        }
        if (bing_wallpaper_mode()) {
            if (key == APP_KEY_UP) {
                switch_bing_wallpaper(-1);
                return true;
            }
            if (key == APP_KEY_DOWN) {
                switch_bing_wallpaper(1);
                return true;
            }
            if (key == APP_KEY_OK || key == APP_KEY_EXTRA) {
                begin_wallpaper_save();
                return true;
            }
        }
        if (key == APP_KEY_EXTRA) {
            open_reader_settings();
            return true;
        }
        if (key == APP_KEY_UP) {
            prev_article_page();
            return true;
        }
        if (key == APP_KEY_DOWN || key == APP_KEY_OK) {
            next_article_page();
            return true;
        }
        return false;
    }
};

void launch_rss_reader()
{
    if (!ensure_wifi_configured_or_show_guide()) return;
    ActivityManager::instance().push(new RssReaderActivity());
}

void launch_bing_wallpaper()
{
    if (!ensure_wifi_configured_or_show_guide()) return;
    ActivityManager::instance().push(new RssReaderActivity(RssReaderActivity::Entry::BingWallpaper));
}

void launch_rss_article(const std::string &title,
                        const std::string &text,
                        const std::string &source_url)
{
    if (title.empty() || text.empty()) return;
    g_external_article = {};
    g_external_article.title = title;
    g_external_article.text = text;
    g_external_article.link = source_url;
    ActivityManager::instance().push(new RssReaderActivity(RssReaderActivity::Entry::ExternalArticle));
}
