#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace weather {

inline constexpr size_t hour_count = 24, day_count = 7, city_limit = 8;
inline constexpr size_t host_limit = 120, id_limit = 64, private_key_input_limit = 192;
inline constexpr float missing = NAN;
enum class Source { QWeather, Amap };
struct Config {
    std::string host, key_id, developer_id, project_id, private_key;
    Source source = Source::QWeather;
    std::string amap_key;
    bool operator==(const Config &other) const;
    bool ready() const;
};
struct Place {
    std::string name, latitude, longitude, adcode;
    bool valid(Source source = Source::QWeather) const;
};
struct City {
    Place place;
    std::string area;
};
struct Conditions {
    std::string time, text, wind_level;
    int icon = 999;
    float temperature = missing, feels_like = missing;
    float humidity = missing, wind = missing, rain = missing;
    float visibility = missing, pressure = missing, uv = missing;
};
struct Day {
    std::string date, sunrise, sunset;
    int icon = 999;
    float low = missing, high = missing, rain = missing;
};
struct Forecast {
    Conditions now;
    std::string air_quality;
    std::array<Conditions, hour_count> hours;
    std::array<Day, day_count> days;
    size_t hours_used = 0, days_used = 0;
    bool available() const { return std::isfinite(now.temperature) || hours_used || days_used; }
};

enum class Error { None, Busy, Network, Clock, Credentials, Quota, Service };
struct Job {
    enum class Kind { Search, Forecast };
    explicit Job(Kind kind) : kind(kind) {}
    Kind kind;
    std::atomic<bool> cancelled{false}, done{false};
    Error error = Error::None;
    Place place;
    std::string query;
    std::vector<City> cities;
    Forecast forecast;
};

std::string normalize_host(std::string_view value);
bool valid_host(std::string_view host);
bool valid_id(std::string_view id);
std::string normalize_private_key(std::string_view key);
bool valid_private_key(std::string_view key);
std::string make_jwt(const Config &config, int64_t now);
std::string encode_query(std::string_view value);
bool parse_now(std::string_view body, Forecast &result);
bool parse_hours(std::string_view body, Forecast &result);
bool parse_days(std::string_view body, Forecast &result);
std::string parse_air_quality(std::string_view body);
bool parse_cities(std::string_view body, std::vector<City> &result);
Config load_config();
Error amap_response_error(std::string_view body);
bool parse_amap_now(std::string_view body, Forecast &result);
bool parse_amap_days(std::string_view body, Forecast &result);
bool parse_amap_cities(std::string_view body, std::vector<City> &result);
Place load_place(Source source);
bool save_config(const Config &config);
bool save_source(Source source);
bool save_place(const Place &place, Source source);
bool start(const std::shared_ptr<Job> &job, const Config &config, const char *language);

} // namespace weather
