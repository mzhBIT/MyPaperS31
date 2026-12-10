#include "activities/MapActivity.h"

#include "activities/StatusBarActivity.h"
#include "activities/HomeActivity.h"
#include "activities/ActivityManager.h"
#include "activities/SettingActivity.h"
#include "activities/MapSearchActivity.h"
#include "activities/MapRouteActivity.h"
#include "map/MapCoordinates.h"
#include "map/AmapClient.h"
#include "map/AmapConfig.h"
#include "map/AmapImageProcessor.h"
#include "map/OfflineMapSource.h"
#include "map/MapSourcePolicy.h"
#include "map/MapScale.h"
#include "map/MapCache.h"
#include <esp_timer.h>
#include "renderer/P4JpegDecoder.h"
#include "renderer/TurboJpegDecoder.h"
#include "storage/app_paths.h"
#include "ui/SystemFont.h"
#include "ui/UiIconData.h"
#include "ui/UiLocale.h"
#include "wifi/wifi_setting.h"

#include <M5Unified.h>
#include <esp_err.h>
#include <esp_log.h>
#include <sdkconfig.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>
#include <atomic>
#include <memory>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace {

constexpr const char *TAG = "MAP";
constexpr int HEADER_H = app_status_bar::height;
constexpr int CONTROL_X_PAD = 18;
constexpr int CONTROL_W = 88;
constexpr int CONTROL_H = 82;
constexpr int CONTROL_GAP = 12;
constexpr int CONTROL_TOP = 110;
constexpr int BOTTOM_BUTTON_W = 180;
constexpr int BOTTOM_BUTTON_MIN_H = 64;
constexpr double MERCATOR_MAX_LATITUDE = 85.051129;
constexpr double PI = 3.14159265358979323846;

struct MapRequest {
    AmapConfig config;
    int width = 0, height = 0;
    uint32_t generation = 0;
    std::atomic<bool> cancel{false}, done{false};
    AmapMapResult result;
    int64_t completed_us = 0; // Published by done's release/acquire pair.
};

void map_fetch_task(void *arg)
{
    std::unique_ptr<std::shared_ptr<MapRequest>> holder(static_cast<std::shared_ptr<MapRequest> *>(arg));
    auto request = *holder;
    {
        AmapClient client;
        const int64_t network_begin = esp_timer_get_time();
        const esp_err_t error = request->cancel.load() ? ESP_ERR_INVALID_STATE
            : wifi_setting_connect_saved(CONFIG_WIFI_SETTING_CONNECT_TIMEOUT_MS);
        const int64_t network_end = esp_timer_get_time();
        if (error == ESP_OK && !request->cancel.load()) {
            request->result = client.fetch_static_map(request->config, request->width,
                                                      request->height, &request->cancel);
        } else request->result.error = esp_err_to_name(error);
        // Release TLS before publishing completion and allowing Quality refresh.
        client.close();
        ESP_LOGI(TAG, "fetch timing: generation=%lu network=%lld request_and_cleanup=%lld us",
                 static_cast<unsigned long>(request->generation), network_end-network_begin,
                 esp_timer_get_time()-network_end);
    }
    request->completed_us = esp_timer_get_time();
    request->done.store(true, std::memory_order_release);
    request.reset();
    holder.reset();
    vTaskDeleteWithCaps(nullptr);
}

bool file_exists(const char *path)
{
    if (!path || !path[0]) return false;
    FILE *file = std::fopen(path, "rb");
    if (!file) return false;
    std::fclose(file);
    return true;
}

std::string localized_map_error(const std::string &error)
{
    using ui_locale::TextId;
    struct ErrorText { const char *source; TextId id; };
    static constexpr ErrorText exact[] = {
        {"Network time synchronization failed", TextId::MapTimeSyncFailed},
        {"AMap returned an invalid image", TextId::MapInvalidImage},
        {"AMap API key is invalid or expired", TextId::MapKeyInvalid},
        {"AMap daily request limit reached", TextId::MapDailyLimit},
        {"AMap request rate limit reached", TextId::MapRateLimit},
        {"AMap API key is not configured", TextId::MapKeyMissing},
        {"Failed to create map cache file", TextId::MapCacheCreateFailed},
        {"Failed to create AMap HTTPS client", TextId::MapHttpsInitFailed},
        {"AMap image is too large", TextId::MapImageTooLarge},
        {"Failed while downloading map image", TextId::MapDownloadFailed},
        {"Failed to commit map cache file", TextId::MapCacheCommitFailed},
    };
    for (const auto &entry : exact) {
        if (error == entry.source) return ui_locale::text(entry.id);
    }
    static constexpr ErrorText prefixes[] = {
        {"AMap connection failed: ", TextId::MapConnectionFailedPrefix},
        {"AMap HTTP error ", TextId::MapHttpErrorPrefix},
    };
    for (const auto &entry : prefixes) {
        const std::string prefix(entry.source);
        if (error.rfind(prefix, 0) == 0) {
            return std::string(ui_locale::text(entry.id)) + error.substr(prefix.size());
        }
    }
    return ui_locale::localize_message(error);
}

class MapActivity final : public StatusBarActivity {
public:
    ~MapActivity() override
    {
        request_home_quality_refresh();
        if (_request) _request->cancel.store(true);
        wifi_setting_release();
    }

    void on_create() override
    {
        amap_config_load(&_config);
        _display_config = _config;
        if (_config.offline || _config.hybrid) {
            if (_config.offline_path.empty()) {
                _message = ui_locale::text(ui_locale::TextId::MapNoPackage);
            } else if (!_offline.open(_config.offline_path.c_str())) {
                _message = offline_error();
            } else {
                if (_config.offline && (!_config.offline_viewport_saved || !_offline.supports(_config.zoom))) {
                    _config.longitude = _offline.center_lon();
                    _config.latitude = _offline.center_lat();
                    _config.zoom = _offline.default_zoom();
                }
                _display_config = _config;
                reload_map();
            }
            if (_config.offline) {
                draw_status(_message, true);
                _dirty = false;
                return;
            }
        }
        // A bare current.img has no viewport identity; do not display it for an
        // unrelated saved center. Verified keyed cache is looked up after EPD idle.
        _has_map = false;
        reload_map();
    }

    bool allow_system_back() const override { return false; }
    bool can_standby() const override { return !_request; }

    void on_show() override
    {
        _cache.reset_index(); // Settings/USB file management may have changed the directory.
        if (_search_selected) { _search_selected = false; reload_map(); }
        _dirty = _draw_quality = true; // Restore the gray map after the search list.
    }

    void loop() override
    {
        if (M5.Display.displayBusy()) return;
        if (_request && _request->done.load(std::memory_order_acquire)) {
            const int64_t commit_begin = esp_timer_get_time();
            const int64_t dispatch_us = commit_begin - _request->completed_us;
            const bool current = !_exit && !_request->cancel.load() &&
                                 _request->generation == _generation;
            auto result = std::move(_request->result);
            const AmapConfig completed = _request->config;
            _request.reset();
            if (current && result.success) {
                app_paths::ensure_dir(app_paths::map_cache_dir());
                app_paths::ensure_dir(app_paths::map_viewport_cache_dir());
                const std::string key = viewport_key(completed);
                std::string path;
                const int64_t store_begin = esp_timer_get_time();
                const bool stored = _cache.store_download(key, result.path.c_str(), result.bytes, result.crc, &path);
                const int64_t store_end = esp_timer_get_time();
                if (!stored) {
                    ESP_LOGW(TAG, "viewport cache store failed; retaining single-image fallback");
                    std::remove(app_paths::map_image_file());
                    if (std::rename(result.path.c_str(), app_paths::map_image_file()) == 0)
                        path = app_paths::map_image_file();
                }
                if (!path.empty()) {
                    _image_path = path;
                    _image_key = stored ? key : "";
                    _map_format = result.format;
                    _has_map = true;
                    _gray_frame.reset();
                    _message.clear();
                    const int64_t nvs_begin = esp_timer_get_time();
                    amap_config_save_viewport(completed.longitude, completed.latitude, completed.zoom, false,completed.hybrid);
                    const int64_t nvs_end = esp_timer_get_time();
                    _display_config = completed;
                    _draw_quality = true;
                    ESP_LOGI(TAG, "commit timing: dispatch=%lld setup=%lld cache=%lld nvs=%lld total=%lld us stored=%d",
                             dispatch_us, store_begin-commit_begin, store_end-store_begin,
                             nvs_end-nvs_begin, esp_timer_get_time()-commit_begin, stored ? 1 : 0);
                } else _message = localized_map_error("Failed to commit map cache file");
            } else if (current) {
                _message = localized_map_error(result.error);
                _selected_place.clear();
                _config = _display_config;
            }
            if (!current) ESP_LOGI(TAG, "discarded stale/cancelled map response; latest generation=%lu",
                                  static_cast<unsigned long>(_generation));
            if (!result.path.empty()) std::remove(result.path.c_str());
            _dirty = true;
        }
        if (_exit) {
            if (!_request && !M5.Display.displayBusy()) {
                ActivityManager::instance().pop();
            }
            return;
        }
        // No drawing, decode, TLS or Wi-Fi initialization alongside an EPD scan.
        if (M5.Display.displayBusy() || _request) return;
        if (_pending && !_config.offline && !_cache_checked) {
            _cache_checked = true;
            if (!_force_network && load_cached_viewport()) _pending = false;
            else if (_config.api_key.empty()) {
                _pending = false;
                _message = ui_locale::text(ui_locale::TextId::SetAmapKeyHint);
                if (_has_map) _config=_display_config;
                _dirty = true;
            }
        }
        if (_dirty) {
            if (_has_map && !_draw_quality) draw_status_only();
            else draw_current(_draw_quality);
            _dirty = false;
            _draw_quality = false;
            return;
        }
        if (_pending) {
            if (_config.offline) render_offline();
            else start_request();
            return;
        }
        StatusBarActivity::loop();
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (event.type == TouchEventType::Back) {
            back();
            return true;
        }
        if (_exit) return true;
        if (event.type == TouchEventType::Tap) {
            if (status_bar_touch(event)) {
                const int width = M5.Display.width();
                if (event.x >= width * 3 / 8 && event.x < width * 5 / 8 &&
                    !_request && !_pending && !M5.Display.displayBusy()) reload_map(true);
                return true;
            }
            if (bottom_button(false).contains(event.x, event.y)) {
                if (!_request && !_pending && !M5.Display.displayBusy()) {
                    launch_map_route(_config,[this](AmapRoute route) { accept_route(std::move(route)); },_route_cache);
                }
                return true;
            }
            if (bottom_button(true).contains(event.x, event.y)) {
                if (!_request && !_pending && !M5.Display.displayBusy()) {
                    launch_map_search(_config, [this](const AmapPlace &place) {
                        _route=AmapRoute{};
                        const auto position = _config.offline
                            ? map_coordinates::gcj02_to_wgs84(place.longitude, place.latitude)
                            : std::make_pair(place.longitude, place.latitude);
                        _config.longitude = position.first; _config.latitude = position.second;
                        _config.zoom = _config.offline ? _offline.default_zoom() : 16;
                        if (_config.offline && _offline.supports(16)) _config.zoom = 16;
                        _selected_place = place.name; _search_selected = true;
                    });
                }
                return true;
            }
            const int x = M5.Display.width() - CONTROL_X_PAD - CONTROL_W;
            if (event.x >= x && event.y >= CONTROL_TOP &&
                event.y < CONTROL_TOP + CONTROL_H) {
                change_zoom(1);
                return true;
            }
            const int minus_y = CONTROL_TOP + CONTROL_H + CONTROL_GAP;
            const int lookup_y = minus_y+CONTROL_H+CONTROL_GAP;
            if (event.x >= M5.Display.width()-CONTROL_X_PAD-156 && event.y >= lookup_y &&
                event.y < lookup_y+2*(CONTROL_H+CONTROL_GAP)) {
                const int relative = event.y-lookup_y;
                if (relative%(CONTROL_H+CONTROL_GAP) >= CONTROL_H) return true;
                if (!_request && !_pending && !M5.Display.displayBusy()) {
                    const bool ip = relative < CONTROL_H+CONTROL_GAP;
                    launch_map_lookup(_display_config,ip,[this](const AmapPlace &place) {
                        _route=AmapRoute{};
                        const auto position = _config.offline
                            ? map_coordinates::gcj02_to_wgs84(place.longitude,place.latitude)
                            : std::make_pair(place.longitude,place.latitude);
                        _config.longitude = position.first; _config.latitude = position.second;
                        _config.zoom = _config.offline ? _offline.default_zoom() : 12;
                        _selected_place = place.name; _search_selected = true;
                    });
                }
                return true;
            }
            if (event.x >= x && event.y >= minus_y && event.y < minus_y + CONTROL_H) {
                change_zoom(-1);
                return true;
            }
            if (!_has_map || !_message.empty()) {
                reload_map(true);
                return true;
            }
        }
        if (event.type == TouchEventType::SwipeLeft ||
            event.type == TouchEventType::SwipeRight ||
            event.type == TouchEventType::SwipeUp ||
            event.type == TouchEventType::SwipeDown) {
            pan(event);
            return true;
        }
        return false;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            back();
            return true;
        }
        if (_exit) return true;
        if (key == APP_KEY_UP) {
            change_zoom(1);
            return true;
        }
        if (key == APP_KEY_DOWN) {
            change_zoom(-1);
            return true;
        }
        if (key == APP_KEY_OK || key == APP_KEY_EXTRA) {
            reload_map(true);
            return true;
        }
        return false;
    }

private:
    AmapConfig _config;
    AmapConfig _display_config;
    std::shared_ptr<MapRequest> _request;
    uint32_t _generation = 0;
    bool _pending = false, _exit = false, _dirty = false, _draw_quality = false;
    AmapGrayFrame _gray_frame;
    OfflineMapSource _offline;
    AmapImageFormat _map_format = AmapImageFormat::Unknown;
    bool _has_map = false;
    std::string _message;
    MapCache _cache{app_paths::map_viewport_cache_dir()};
    std::string _image_path, _image_key;
    bool _force_network = false, _cache_checked = false;
    bool _search_selected = false;
    std::string _selected_place;
    AmapRoute _route;
    std::shared_ptr<MapRouteCache> _route_cache=std::make_shared<MapRouteCache>();

    static double mercator_y(double lat) {
        const double r=std::max(-MERCATOR_MAX_LATITUDE,std::min(MERCATOR_MAX_LATITUDE,lat))*PI/180;
        return (1-std::log(std::tan(r)+1/std::cos(r))/PI)/2;
    }

    void accept_route(AmapRoute route) {
        if (!route.success || route.points.empty()) return;
        AmapRoute original=route; // Keep canonical GCJ-02 geometry across source switches.
        if (_config.offline) {
            const auto sw=map_coordinates::gcj02_to_wgs84(route.west,route.south);
            const auto ne=map_coordinates::gcj02_to_wgs84(route.east,route.north);
            route.west=sw.first; route.south=sw.second;
            route.east=ne.first; route.north=ne.second;
            for (auto &point : route.points) point=map_coordinates::gcj02_to_wgs84(point.first,point.second);
            for (auto *point : {&route.origin,&route.destination}) {
                const auto p=map_coordinates::gcj02_to_wgs84(point->longitude,point->latitude);
                point->longitude=p.first; point->latitude=p.second;
            }
        }
        double west=route.origin.longitude,east=west,south=route.origin.latitude,north=south;
        west=std::min(west,route.west); east=std::max(east,route.east);
        south=std::min(south,route.south); north=std::max(north,route.north);
        for (const auto &p : route.points) {
            west=std::min(west,p.first); east=std::max(east,p.first);
            south=std::min(south,p.second); north=std::max(north,p.second);
        }
        west=std::min(west,route.destination.longitude); east=std::max(east,route.destination.longitude);
        south=std::min(south,route.destination.latitude); north=std::max(north,route.destination.latitude);
        const double y0=mercator_y(north),y1=mercator_y(south);
        _config.longitude=(west+east)/2;
        _config.latitude=std::atan(std::sinh(PI*(1-y0-y1)))*180/PI;
        int zoom=map_scale::online_max_zoom;
        for (;zoom>1;--zoom) {
            const double world=map_scale::world_pixels(uint8_t(zoom));
            if ((east-west)/360*world<M5.Display.width()-100 &&
                (y1-y0)*world<M5.Display.height()-HEADER_H-100) break;
        }
        if (_config.offline) {
            zoom=std::max(int(_offline.min_zoom()),std::min(int(_offline.max_zoom()),zoom));
            while (zoom>_offline.min_zoom() && !_offline.supports(uint8_t(zoom))) --zoom;
        } else zoom=std::max(int(map_scale::online_min_zoom),zoom);
        _config.zoom=uint8_t(zoom); _selected_place.clear(); _route=std::move(original); _search_selected=true;
    }

    static void draw_map_marker(int x, int y, const IconBitmap1bpp &icon) {
        const auto &background = ui_icons::map_marker_background;
        M5.Display.drawBitmap(x-background.anchor_x, y-background.anchor_y,
                              background.data, background.width, background.height, TFT_WHITE);
        M5.Display.drawBitmap(x-icon.anchor_x, y-icon.anchor_y,
                              icon.data, icon.width, icon.height, TFT_BLACK);
    }

    void draw_route() {
        if (!_route.success || _route.points.size()<2) return;
        const int64_t begin=esp_timer_get_time();
        const double world=map_scale::world_pixels(_display_config.zoom);
        auto screen=[&](double lon,double lat) {
            if (_display_config.offline) {
                const auto p=map_coordinates::gcj02_to_wgs84(lon,lat);
                lon=p.first; lat=p.second;
            }
            return std::make_pair(int(std::lround((lon-_display_config.longitude)/360*world+M5.Display.width()/2)),
                int(std::lround((mercator_y(lat)-mercator_y(_display_config.latitude))*world+M5.Display.height()/2)));
        };
        M5.Display.setClipRect(0,HEADER_H,M5.Display.width(),M5.Display.height()-HEADER_H);
        // Solid ~5 px route, without halo or per-pixel antialiasing. Clip
        // before triangle filling to bound work even at high zoom levels.
        auto stroke=[&](double x0,double y0,double x1,double y1) {
            const double dx=x1-x0,dy=y1-y0;
            double lo=0,hi=1;
            auto edge=[&](double p,double q) {
                if (p==0) return q>=0;
                const double t=q/p;
                if (p<0) lo=std::max(lo,t); else hi=std::min(hi,t);
                return lo<=hi;
            };
            constexpr int radius=2;
            if (!edge(-dx,x0+radius+1) ||
                !edge(dx,M5.Display.width()+radius-x0) ||
                !edge(-dy,y0-HEADER_H+radius+1) ||
                !edge(dy,M5.Display.height()+radius-y0)) return false;
            x1=x0+hi*dx; y1=y0+hi*dy;
            x0+=lo*dx; y0+=lo*dy;
            const double length=std::hypot(x1-x0,y1-y0);
            const double nx=length>0 ? -(y1-y0)*radius/length : 0;
            const double ny=length>0 ? (x1-x0)*radius/length : 0;
            const int ax=std::lround(x0+nx),ay=std::lround(y0+ny);
            const int bx=std::lround(x0-nx),by=std::lround(y0-ny);
            const int cx=std::lround(x1+nx),cy=std::lround(y1+ny);
            const int ex=std::lround(x1-nx),ey=std::lround(y1-ny);
            M5.Display.fillTriangle(ax,ay,bx,by,cx,cy,TFT_BLACK);
            M5.Display.fillTriangle(bx,by,ex,ey,cx,cy,TFT_BLACK);
            M5.Display.fillCircle(std::lround(x0),std::lround(y0),radius,TFT_BLACK);
            M5.Display.fillCircle(std::lround(x1),std::lround(y1),radius,TFT_BLACK);
            return true;
        };
        size_t drawn=0;
        auto previous=screen(_route.points.front().first,_route.points.front().second);
        for (size_t i=1;i<_route.points.size();++i) {
            const auto current=screen(_route.points[i].first,_route.points[i].second);
            if (current==previous) continue;
            if (stroke(previous.first,previous.second,current.first,current.second)) ++drawn;
            previous=current;
        }
        for (const auto *p : {&_route.origin,&_route.destination}) {
            const auto xy=screen(p->longitude,p->latitude);
            draw_map_marker(xy.first, xy.second,
                            p == &_route.origin ? ui_icons::map_origin : ui_icons::map_destination);
        }
        M5.Display.clearClipRect();
        ESP_LOGI(TAG,"route draw: points=%u segments=%u time=%lld us",
                 unsigned(_route.points.size()),unsigned(drawn),
                 static_cast<long long>(esp_timer_get_time()-begin));
    }

    std::string viewport_key(const AmapConfig &c) const
    {
        return MapCache::key(c, M5.Display.width(), M5.Display.height(),
                            MYPAPER_AMAP_LOW_RES_PIPELINE ? 1 : 2);
    }

    bool load_cached_viewport()
    {
        const std::string key = viewport_key(_config);
        std::string path;
        const int64_t begin = esp_timer_get_time();
        if (!_cache.lookup(key, &path)) return false;
        const auto format = AmapClient::probe_image(path.c_str());
        if (format == AmapImageFormat::Unknown) { _cache.invalidate(key); return false; }
        _image_path = path; _image_key = key;
        _map_format = format; _gray_frame.reset(); _has_map = true;
        _display_config = _config;
        _message = ui_locale::text(ui_locale::TextId::CachedMap);
        _draw_quality = _dirty = true;
        amap_config_save_viewport(_config.longitude, _config.latitude, _config.zoom,false,_config.hybrid);
        ESP_LOGI(TAG, "viewport cache hit z=%u time=%lld us", unsigned(_config.zoom),
                 static_cast<long long>(esp_timer_get_time()-begin));
        return true;
    }

    void back()
    {
        _exit = true;
        _pending = false;
        if (_request) _request->cancel.store(true);
        ESP_LOGI(TAG, "cancel requested; waiting for network worker cleanup");
        // Keep the Activity alive until its worker releases USB/Wi-Fi/TLS objects.
        // This avoids shutting down a network transport underneath a blocked read.
    }

    void change_zoom(int delta)
    {
        int target = static_cast<int>(_config.zoom) + delta;
        if (_config.hybrid) {
            target=std::max(1,std::min(int(map_scale::online_max_zoom),target));
            while (target<=16 && _offline.is_open() && target>=_offline.min_zoom() &&
                   !_offline.supports(uint8_t(target))) target+=delta;
            if (target<1 || target>map_scale::online_max_zoom || (target<=16 && _offline.is_open() && target<_offline.min_zoom())) return;
        } else if (_config.offline) {
            while (target >= _offline.min_zoom() && target <= _offline.max_zoom() &&
                   !_offline.supports(static_cast<uint8_t>(target))) target += delta;
            if (target < _offline.min_zoom() || target > _offline.max_zoom()) return;
        } else target = std::max(int(map_scale::online_min_zoom), std::min(int(map_scale::online_max_zoom), target));
        if (target == _config.zoom) return;
        _config.zoom = static_cast<uint8_t>(target);
        reload_map();
    }

    void pan(const TouchEvent &event)
    {
        _selected_place.clear();
        int dx = event.dx;
        int dy = event.dy;
        if (dx == 0 && event.type == TouchEventType::SwipeLeft) dx = -M5.Display.width() / 3;
        if (dx == 0 && event.type == TouchEventType::SwipeRight) dx = M5.Display.width() / 3;
        if (dy == 0 && event.type == TouchEventType::SwipeUp) dy = -M5.Display.height() / 3;
        if (dy == 0 && event.type == TouchEventType::SwipeDown) dy = M5.Display.height() / 3;

        const double world_size = map_scale::world_pixels(_config.zoom);
        double world_x = (_config.longitude + 180.0) / 360.0 * world_size;
        const double latitude = std::max(-MERCATOR_MAX_LATITUDE,
                                         std::min(MERCATOR_MAX_LATITUDE, _config.latitude));
        const double radians = latitude * PI / 180.0;
        double world_y = (1.0 - std::log(std::tan(radians) + 1.0 / std::cos(radians)) /
                                  PI) * 0.5 * world_size;
        // Both sources now use the same displayed pixels per geographic unit.
        world_x -= static_cast<double>(dx);
        world_y -= static_cast<double>(dy);
        world_x = std::fmod(world_x, world_size);
        if (world_x < 0.0) world_x += world_size;
        world_y = std::max(0.0, std::min(world_size, world_y));

        const double longitude = world_x / world_size * 360.0 - 180.0;
        const double mercator = PI * (1.0 - 2.0 * world_y / world_size);
        const double new_latitude = std::atan(std::sinh(mercator)) * 180.0 / PI;
        _config.longitude = longitude;
        _config.latitude = new_latitude;
        reload_map();
    }

    bool reload_map(bool force_network = false)
    {
        if (map_source_policy::apply_zoom(_config,_config.zoom))
            ESP_LOGI(TAG,"hybrid source=%s z=%u",_config.offline?"offline":"online",unsigned(_config.zoom));
        if (_config.offline && !_offline.is_open()) {
            _message = ui_locale::text(_config.offline_path.empty() ?
                ui_locale::TextId::MapNoPackage : ui_locale::TextId::MapPackInvalid);
            _dirty = true;
            return false;
        }
        _force_network = force_network;
        _cache_checked = false;
        _message = ui_locale::text(ui_locale::TextId::LoadingMap);
        ++_generation;
        _pending = true;
        _dirty = true;
        if (_request) _request->cancel.store(true);
        return true;
    }

    void start_request()
    {
        _request = std::make_shared<MapRequest>();
        _request->config = _config;
        _request->generation = _generation;
        _request->width = M5.Display.width();
        _request->height = M5.Display.height();
        auto *context = new std::shared_ptr<MapRequest>(_request);
        // NVS/Wi-Fi initialization can disable flash cache: keep the stack internal.
        if (xTaskCreatePinnedToCoreWithCaps(map_fetch_task, "amap_fetch", 16384, context,
                                          1, nullptr, 0,
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            delete context;
            _request.reset();
            _message = localized_map_error("AMap connection failed: ESP_ERR_NO_MEM");
            if (_has_map) _config=_display_config;
            _dirty = true;
        }
        _pending = false;
        ESP_LOGI(TAG, "request queued generation=%lu", static_cast<unsigned long>(_generation));
    }

    std::string offline_error() const
    {
        using ui_locale::TextId;
        TextId id = TextId::MapPackInvalid;
        switch (_offline.error()) {
        case OfflineMap::Error::Io: id = TextId::MapReadFailed; break;
        case OfflineMap::Error::Memory: id = TextId::MapOutOfMemory; break;
        case OfflineMap::Error::Range: id = TextId::MapOutOfRange; break;
        case OfflineMap::Error::Missing: id = TextId::MapMissingTiles; break;
        default: break;
        }
        return ui_locale::text(id);
    }

    void render_offline()
    {
        _pending = false;
        const int64_t begin = esp_timer_get_time();
        if (_offline.render(_config.longitude, _config.latitude, _config.zoom,
                            M5.Display.width(), M5.Display.height())) {
            _has_map = true;
            _display_config = _config;
            _message.clear();
            amap_config_save_viewport(_config.longitude, _config.latitude, _config.zoom, true,_config.hybrid);
            _draw_quality = true;
        } else {
            _message = offline_error();
            _selected_place.clear();
            _config = _display_config;
        }
        const auto stats = _offline.stats();
        ESP_LOGI(TAG, "offline viewport z=%u tiles_read=%lu cache_hits=%lu time=%lld us pack=%s",
                 unsigned(_config.zoom), static_cast<unsigned long>(stats.read),
                 static_cast<unsigned long>(stats.hits),
                 static_cast<long long>(esp_timer_get_time()-begin), _offline.active_path());
        _dirty = true;
    }

    bool draw_image(bool png_prepared = false)
    {
        if (_display_config.offline) {
            const auto *data = _offline.frame();
            if (!data) return false;
            auto *panel = M5.Display.getPanel();
            if (panel && panel->writeNativeGrayscale4(data, M5.Display.width(), M5.Display.height())) return true;
            // Generic backend fallback preserves all 16 gray levels.
            const int width = M5.Display.width();
            for (int y = 0; y < M5.Display.height(); ++y) {
                for (int x = 0; x < width; ++x) {
                    const size_t n = size_t(y)*width+x;
                    const uint8_t g = ((data[n/2] >> ((n&1) ? 0 : 4)) & 15)*17;
                    M5.Display.drawPixel(x, y, M5.Display.color565(g,g,g));
                }
                if (y % 64 == 63) vTaskDelay(1);
            }
            return true;
        }
        const char *path = _image_path.c_str();
        if (!file_exists(path)) return false;
        if (_map_format == AmapImageFormat::Png) {
#if MYPAPER_AMAP_LOW_RES_PIPELINE
            if (!_gray_frame.valid() && !png_prepared &&
                !_gray_frame.load_png(path,
                                      static_cast<uint16_t>(M5.Display.width()),
                                      static_cast<uint16_t>(M5.Display.height()))) {
                ESP_LOGW(TAG, "processed map unavailable; using direct PNG fallback");
            }
            if (_gray_frame.valid()) {
                auto *panel = M5.Display.getPanel();
                if (panel && panel->writeNativeGrayscale4(
                                 _gray_frame.data(),
                                 _gray_frame.width(),
                                 _gray_frame.height())) {
                    return true;
                }
                ESP_LOGW(TAG, "native map import unavailable; using direct PNG fallback");
            }
#endif
#if MYPAPER_AMAP_LOW_RES_PIPELINE
            const float fallback_zoom = _gray_frame.valid()
                                            ? static_cast<float>(_gray_frame.nearest_scale())
                                            : 2.0f;
            return M5.Display.drawPngFile(path, 0, 0,
                                          M5.Display.width(), M5.Display.height(),
                                          0, 0, fallback_zoom, fallback_zoom);
#else
            return M5.Display.drawPngFile(path, 0, 0);
#endif
        }
        if (_map_format == AmapImageFormat::Jpeg) {
            p4_jpeg::DrawStats hardware;
            if (p4_jpeg::draw_file(M5.Display, path, 0, 0,
                                   M5.Display.width(), M5.Display.height(), &hardware)) {
                return true;
            }
            if (M5.Display.drawJpgFile(path, 0, 0)) return true;
            turbo_jpeg::DrawStats software;
            return turbo_jpeg::draw_file(M5.Display, path, 0, 0,
                                         M5.Display.width(), M5.Display.height(), &software);
        }
        return false;
    }

    static app_status_bar_layout::Rect bottom_button(bool search)
    {
        const int width = M5.Display.width();
        const int w = std::min(BOTTOM_BUTTON_W, width / 2 - 2 * CONTROL_X_PAD);
        const int h = std::max(BOTTOM_BUTTON_MIN_H, system_font::line_height() + 14);
        return {search ? width - CONTROL_X_PAD - w : CONTROL_X_PAD,
                M5.Display.height() - CONTROL_X_PAD - h, w, h};
    }

    void draw_controls()
    {
        const int x = M5.Display.width() - CONTROL_X_PAD - CONTROL_W;
        const int minus_y = CONTROL_TOP + CONTROL_H + CONTROL_GAP;
        M5.Display.fillRoundRect(x, CONTROL_TOP, CONTROL_W, CONTROL_H, 8, TFT_WHITE);
        M5.Display.drawRoundRect(x, CONTROL_TOP, CONTROL_W, CONTROL_H, 8, TFT_BLACK);
        system_font::draw_center(M5.Display, "+", x + CONTROL_W / 2,
                                 CONTROL_TOP + 13, TFT_BLACK);
        M5.Display.fillRoundRect(x, minus_y, CONTROL_W, CONTROL_H, 8, TFT_WHITE);
        M5.Display.drawRoundRect(x, minus_y, CONTROL_W, CONTROL_H, 8, TFT_BLACK);
        system_font::draw_center(M5.Display, "-", x + CONTROL_W / 2,
                                 minus_y + 13, TFT_BLACK);
        const int lookup_x = M5.Display.width()-CONTROL_X_PAD-156;
        for (int i = 0; i < 2; ++i) {
            const int y = minus_y+(i+1)*(CONTROL_H+CONTROL_GAP);
            M5.Display.fillRoundRect(lookup_x,y,156,CONTROL_H,8,TFT_WHITE);
            M5.Display.drawRoundRect(lookup_x,y,156,CONTROL_H,8,TFT_BLACK);
            system_font::draw_center(M5.Display,system_font::ellipsize(ui_locale::text(i == 0 ?
                ui_locale::TextId::MapIpLocation : ui_locale::TextId::MapAddress),140),lookup_x+78,y+13,TFT_BLACK);
        }
        for (const bool search : {false, true}) {
            const auto box = bottom_button(search);
            const auto id = search ? ui_locale::TextId::MapSearchAction : ui_locale::TextId::MapRoute;
            const auto label = system_font::ellipsize(ui_locale::text(id), box.w - 16);
            M5.Display.fillRoundRect(box.x, box.y, box.w, box.h, 8, TFT_WHITE);
            M5.Display.drawRoundRect(box.x, box.y, box.w, box.h, 8, TFT_BLACK);
            system_font::draw_center(M5.Display, label, box.x + box.w / 2,
                system_font::centered_y(label, box.y + box.h / 2, system_font::pixel_size()), TFT_BLACK);
        }
    }

    bool draw_message_banner(const std::string &message)
    {
        // Hide routine prompts and coordinates. Only errors overlay the map.
        if (message.empty() || message==ui_locale::text(ui_locale::TextId::LoadingMap) ||
            message==ui_locale::text(ui_locale::TextId::CachedMap)) return false;
        const int width = M5.Display.width();
        const int y = HEADER_H;
        M5.Display.fillRect(0, y, width, 70, TFT_WHITE);
        system_font::draw_center(M5.Display,
                                 system_font::ellipsize(message, width - 30),
                                 width / 2, y + 11, TFT_BLACK);
        return true;
    }

    void draw_status_only()
    {
        if (_message.empty() || _message==ui_locale::text(ui_locale::TextId::LoadingMap) ||
            _message==ui_locale::text(ui_locale::TextId::CachedMap)) return;
        // Keep the existing gray map untouched while showing loading/error text.
        // Importing the whole map for a Text status update would quantize it again.
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        draw_message_banner(_message);
        M5.Display.display(0, HEADER_H, M5.Display.width(), 70);
        M5.Display.endWrite();
    }

    void draw_map(bool quality, const std::string &message)
    {
        const int64_t begin = esp_timer_get_time();
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_text);
        const int64_t setup_end = esp_timer_get_time();
        bool png_prepared = false;
        const uint8_t *full_frame = nullptr;
        if (_display_config.offline) full_frame = _offline.frame();
#if MYPAPER_AMAP_LOW_RES_PIPELINE
        else if (_map_format == AmapImageFormat::Png) {
            png_prepared = true;
            if (!_gray_frame.valid() && !_gray_frame.load_png(_image_path.c_str(),
                    uint16_t(M5.Display.width()), uint16_t(M5.Display.height()))) {
                ESP_LOGW(TAG, "processed map unavailable; using direct PNG fallback");
            }
            if (_gray_frame.valid() && _gray_frame.width() == M5.Display.width() &&
                _gray_frame.height() == M5.Display.height()) full_frame = _gray_frame.data();
        }
#endif
        const int64_t prepared = esp_timer_get_time();
        auto *panel = M5.Display.getPanel();
        const bool full_import = full_frame && panel && panel->writeNativeGrayscale4(
            full_frame, M5.Display.width(), M5.Display.height());
        const int64_t imported = esp_timer_get_time();
        // Only a successful full-frame overwrite makes clearing redundant.
        // Decode/import failure follows the original white-clear fallback.
        if (!full_import) M5.Display.fillScreen(TFT_WHITE);
        const int64_t clear_end = esp_timer_get_time();
        if (!full_import && !draw_image(png_prepared)) {
            if (!_display_config.offline && !_image_key.empty()) _cache.invalidate(_image_key);
            _has_map = false;
            system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::MapDecodeFailed),
                                     M5.Display.width() / 2,
                                     M5.Display.height() / 2, TFT_BLACK);
        }
        const int64_t image_end = esp_timer_get_time();
        draw_route();
        draw_header(ui_locale::text(ui_locale::TextId::Map));
        draw_controls();
        if (!_selected_place.empty() && _config.longitude == _display_config.longitude &&
            _config.latitude == _display_config.latitude) {
            const int cx = M5.Display.width()/2, cy = M5.Display.height()/2;
            draw_map_marker(cx, cy, ui_icons::map_selected);
            const auto name = system_font::ellipsize(_selected_place, M5.Display.width()-40);
            const int label_width = system_font::measure(name)+16;
            M5.Display.fillRect(cx-label_width/2, cy+18, label_width, system_font::line_height(), TFT_WHITE);
            system_font::draw_center(M5.Display, name, cx, cy+18, TFT_BLACK);
        }
        if (_display_config.offline) {
            // Source attribution is an overlay, not a full-width footer.
            constexpr const char *credit = "(c) OpenStreetMap contributors";
            M5.Display.setTextSize(1);
            const int w = M5.Display.textWidth(credit, &fonts::Font2);
            const int h = M5.Display.fontHeight(&fonts::Font2);
            const auto route_button = bottom_button(false);
            const int x = route_button.x;
            const int y = route_button.y - h - 10;
            M5.Display.fillRect(x-2, y-2, w+4, h+4, TFT_WHITE);
            M5.Display.setTextDatum(textdatum_t::top_left);
            M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
            M5.Display.drawString(credit, x, y, &fonts::Font2);
        }
        draw_message_banner(message);
        const int64_t overlay_end = esp_timer_get_time();
        M5.Display.display();
        const int64_t submit_end = esp_timer_get_time();
        M5.Display.endWrite();
        ESP_LOGI(TAG, "draw timing: setup=%lld clear=%lld image=%lld overlays=%lld submit=%lld end_write=%lld total=%lld us source=%s clear_skipped=%d",
                 setup_end-begin, clear_end-imported, (prepared-setup_end)+(imported-prepared)+(image_end-clear_end),
                 overlay_end-image_end, submit_end-overlay_end,
                 esp_timer_get_time()-submit_end, esp_timer_get_time()-begin,
                 _display_config.offline ? "offline" : "online", full_import ? 1 : 0);
    }

    void draw_status(const std::string &message, bool quality)
    {
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_text);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::Map));
        draw_controls();
        system_font::draw_center(M5.Display, system_font::ellipsize(message,
                                 M5.Display.width() - 40), M5.Display.width() / 2,
                                 M5.Display.height() / 2 - 20, TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
    }

    void draw_current(bool quality)
    {
        if (_has_map) draw_map(quality, _message);
        else draw_status(_message.empty() ? ui_locale::text(ui_locale::TextId::TapToLoadMap)
                                          : _message, quality);
    }
};

} // namespace

void launch_map()
{
    AmapConfig config; amap_config_load(&config);
    if (!config.offline && !config.hybrid && !ensure_wifi_configured_or_show_guide()) return;
    ActivityManager::instance().push(new MapActivity());
}
