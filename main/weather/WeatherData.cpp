#include "weather/Weather.h"

#include "ui/Utf8Text.h"
#include "utils/Json.h"
#include <algorithm>
#include <cstdlib>

namespace weather {
namespace {
namespace json = app_json;

bool digit(char c) { return c >= '0' && c <= '9'; }
bool alnum(char c)
{
    return digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool coordinate(const std::string &s, double limit)
{
    if (s.empty() || s.size() > 16) return false;
    size_t i = s[0] == '-' ? 1 : 0;
    const size_t first = i;
    while (i < s.size() && digit(s[i])) ++i;
    if (i == first) return false;
    if (i < s.size() && s[i] == '.') {
        const size_t point = i++;
        while (i < s.size() && digit(s[i])) ++i;
        if (i == point + 1) return false;
    }
    return i == s.size() && std::abs(std::strtod(s.c_str(), nullptr)) <= limit;
}

std::string_view member(std::string_view object, const char *key)
{
    std::string_view result;
    json::member(object, key, &result);
    return result;
}

std::string field(std::string_view object, const char *key, size_t limit = 80)
{
    const auto encoded = member(object, key);
    std::string value;
    if (encoded.size() > limit * 6 + 2 || !json::string(encoded, &value) ||
        !ui::utf8::valid(value) ||
        std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 0x20; })) return {};
    return ui::utf8::truncate_bytes(value, limit);
}

float number(std::string_view s, float low, float high)
{
    if (s.empty() || s.size() > 24) return missing;
    const std::string part(s);
    char *end = nullptr;
    const float value = std::strtof(part.c_str(), &end);
    return end == part.c_str() + part.size() && std::isfinite(value) &&
        value >= low && value <= high ? value : missing;
}

float measure(std::string_view object, const char *key, float low, float high)
{
    return number(member(member(object, key), "value"), low, high);
}

int icon(std::string_view condition)
{
    const auto code = field(condition, "code", 5);
    if (code.empty() || !std::all_of(code.begin(), code.end(), digit)) return 999;
    return std::atoi(code.c_str());
}

std::string date(std::string_view object, const char *key)
{
    auto s = field(object, key, 35);
    if (s.size() < 10 || s[4] != '-' || s[7] != '-' ||
        !std::all_of(s.begin(), s.begin() + 4, digit) ||
        !digit(s[5]) || !digit(s[6]) || !digit(s[8]) || !digit(s[9])) return {};
    return s.substr(0, 10);
}

std::string clock(std::string_view object, const char *key)
{
    auto s = field(object, key, 35);
    if (s.size() < 16 || (s[10] != 'T' && s[10] != ' ') || s[13] != ':' ||
        !digit(s[11]) || !digit(s[12]) || !digit(s[14]) || !digit(s[15])) return {};
    return s.substr(11, 5);
}

Conditions conditions(std::string_view object, const char *time_key)
{
    const auto cond = member(object, "condition");
    Conditions result;
    result.time = clock(object, time_key);
    result.text = field(cond, "text");
    result.icon = icon(cond);
    result.temperature = measure(object, "temperature", -110, 70);
    result.feels_like = measure(object, "feelsLike", -150, 100);
    result.humidity = number(member(object, "humidity"), 0, 1);
    result.wind = measure(member(object, "wind"), "speed", 0, 200);
    result.rain = number(member(member(object, "precipitation"), "probability"), 0, 1);
    result.visibility = measure(object, "visibility", 0, 1000000);
    result.pressure = measure(object, "pressure", 0, 2000);
    result.uv = number(member(object, "uvIndex"), 0, 50);
    return result;
}
} // namespace

std::string normalize_host(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    value = value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
    if (value.substr(0, 8) == "https://") value.remove_prefix(8);
    if (!value.empty() && value.back() == '/') value.remove_suffix(1);
    return std::string(value);
}

bool valid_host(std::string_view host)
{
    constexpr std::string_view suffix = ".qweatherapi.com";
    if (host.size() <= suffix.size() || host.size() > host_limit ||
        host.substr(host.size() - suffix.size()) != suffix) return false;
    while (!host.empty()) {
        const auto dot = host.find('.');
        const auto label = host.substr(0, dot);
        if (label.empty() || label.size() > 63 || !alnum(label.front()) || !alnum(label.back()) ||
            !std::all_of(label.begin(), label.end(), [](char c) { return alnum(c) || c == '-'; })) return false;
        if (dot == std::string_view::npos) break;
        host.remove_prefix(dot + 1);
    }
    return true;
}

bool valid_id(std::string_view key)
{
    return !key.empty() && key.size() <= id_limit &&
        std::all_of(key.begin(), key.end(), [](char c) { return alnum(c) || c == '-' || c == '_'; });
}

bool Config::ready() const
{
    if (source == Source::Amap) return !amap_key.empty();
    return valid_host(host) && valid_id(key_id) && valid_id(developer_id) &&
        valid_id(project_id) && valid_private_key(private_key);
}

bool Config::operator==(const Config &other) const
{
    return source == other.source && amap_key == other.amap_key &&
        host == other.host && key_id == other.key_id && developer_id == other.developer_id &&
        project_id == other.project_id && private_key == other.private_key;
}
bool Place::valid(Source source) const
{
    if (name.empty() || name.size() > 80 || !ui::utf8::valid(name) ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 0x20; })) return false;
    if (source == Source::Amap)
        return adcode.size() == 6 && adcode != "000000" &&
            std::all_of(adcode.begin(), adcode.end(), digit);
    return coordinate(latitude, 90) && coordinate(longitude, 180);
}

std::string encode_query(std::string_view input)
{
    std::string encoded;
    constexpr char hex[] = "0123456789ABCDEF";
    for (unsigned char c : input) {
        if (alnum(c) || c == '-' || c == '_' || c == '.' || c == '~') encoded.push_back(c);
        else {
            encoded.push_back('%');
            encoded.push_back(hex[c >> 4]);
            encoded.push_back(hex[c & 15]);
        }
    }
    return encoded;
}

bool parse_now(std::string_view body, Forecast &result)
{
    auto now = conditions(body, "validTime");
    if (!std::isfinite(now.temperature)) return false;
    result.now = std::move(now);
    return true;
}

bool parse_hours(std::string_view body, Forecast &result)
{
    json::ObjectIterator list(member(body, "hours"));
    std::string_view item;
    while (result.hours_used < result.hours.size() && list.next(&item)) {
        auto hour = conditions(item, "forecastTime");
        if (!hour.time.empty() && std::isfinite(hour.temperature))
            result.hours[result.hours_used++] = std::move(hour);
    }
    return result.hours_used != 0;
}

bool parse_days(std::string_view body, Forecast &result)
{
    json::ObjectIterator list(member(body, "days"));
    std::string_view item;
    while (result.days_used < result.days.size() && list.next(&item)) {
        const auto daytime = member(item, "daytime");
        const auto night = member(item, "nighttime");
        const auto astro = member(item, "astro");
        Day day;
        day.date = date(daytime, "forecastStartTime");
        if (day.date.empty()) day.date = date(item, "forecastStartTime");
        day.high = measure(item, "temperatureMax", -110, 70);
        day.low = measure(item, "temperatureMin", -110, 70);
        if (day.date.empty() || !(day.high >= day.low)) continue;
        day.icon = icon(member(daytime, "condition"));
        day.sunrise = clock(astro, "sunrise");
        day.sunset = clock(astro, "sunset");
        const float rain_day = number(member(member(daytime, "precipitation"), "probability"), 0, 1);
        const float rain_night = number(member(member(night, "precipitation"), "probability"), 0, 1);
        day.rain = std::fmax(rain_day, rain_night);
        result.days[result.days_used++] = std::move(day);
    }
    return result.days_used != 0;
}

std::string parse_air_quality(std::string_view body)
{
    json::ObjectIterator indexes(member(body, "indexes"));
    std::string_view item;
    std::string local, universal;
    while (indexes.next(&item)) {
        const auto code = field(item, "code", 24);
        auto value = field(item, "aqiDisplay", 16);
        if (code.empty() || value.empty()) continue;
        if (code == "cn-mee") return value;
        if (code == "qaqi") {
            if (universal.empty()) universal = std::move(value);
        } else if (local.empty()) {
            local = std::move(value);
        }
    }
    return local.empty() ? universal : local;
}

bool parse_cities(std::string_view body, std::vector<City> &result)
{
    if (field(body, "code", 3) == "404") return true;
    if (field(body, "code", 3) != "200") return false;
    json::ObjectIterator list(member(body, "location"));
    std::string_view item;
    while (result.size() < city_limit && list.next(&item)) {
        City city{{field(item, "name"), field(item, "lat", 16), field(item, "lon", 16), {}}, {}};
        if (!city.place.valid()) continue;
        for (const char *key : {"adm2", "adm1", "country"}) {
            const auto part = field(item, key, 48);
            if (part.empty() || part == city.place.name || city.area.find(part) != std::string::npos) continue;
            if (!city.area.empty()) city.area += " / ";
            city.area += part;
        }
        result.push_back(std::move(city));
    }
    return true;
}

namespace {
float amap_number(std::string_view object, const char *key, float low, float high)
{
    const auto value = member(object, key);
    if (value.starts_with('"')) return number(field(object, key, 24), low, high);
    return number(value, low, high);
}

int amap_icon(std::string_view text)
{
    const auto has = [text](std::string_view part) { return text.find(part) != std::string_view::npos; };
    if (text == "晴") return 100;
    if (text == "阴") return 104;
    if (text == "少云") return 102;
    if (has("云")) return 101;
    if (has("雨夹雪")) return 404;
    if (has("雷")) return has("冰雹") ? 304 : 302;
    if (has("雪")) {
        if (has("暴")) return 403;
        if (has("大")) return 402;
        if (has("中")) return 401;
        return 400;
    }
    if (has("雨")) {
        if (has("暴")) return 310;
        if (has("大")) return 307;
        if (has("中")) return 306;
        return has("阵") ? 300 : 305;
    }
    if (has("沙尘暴")) return 507;
    if (has("沙") || has("尘")) return 503;
    if (has("霾")) return 502;
    if (has("雾")) return 501;
    return 999;
}

void add_amap_city(std::string_view item, const std::string &parent, std::vector<City> &result)
{
    if (result.size() >= city_limit) return;
    const auto level = field(item, "level", 12);
    if (level != "province" && level != "city" && level != "district") return;
    City city{{field(item, "name"), {}, {}, field(item, "adcode", 16)}, parent};
    if (!city.place.valid(Source::Amap) ||
        std::any_of(result.begin(), result.end(), [&](const City &entry) {
            return entry.place.adcode == city.place.adcode;
        })) return;
    if (!city.area.empty()) city.area += " / ";
    city.area += city.place.adcode;
    result.push_back(std::move(city));
}
}

Error amap_response_error(std::string_view body)
{
    if (field(body, "status", 3) == "1") return Error::None;
    const auto code = field(body, "infocode", 5);
    if (code == "10001" || code == "10002" || code == "10005" || code == "10007" ||
        code == "10008" || code == "10009" || code == "10013") return Error::Credentials;
    if (code == "10003" || code == "10004" || code == "10010" || code == "10014" ||
        code == "10019" || code == "10020" || code == "10021") return Error::Quota;
    return Error::Service;
}

bool parse_amap_now(std::string_view body, Forecast &result)
{
    json::ObjectIterator list(member(body, "lives"));
    std::string_view live;
    if (!list.next(&live)) return false;
    Conditions now;
    now.temperature = amap_number(live, "temperature", -110, 70);
    if (!std::isfinite(now.temperature)) return false;
    now.time = clock(live, "reporttime");
    now.text = field(live, "weather");
    now.icon = amap_icon(now.text);
    now.humidity = amap_number(live, "humidity", 0, 100) / 100;
    now.wind_level = field(live, "windpower", 16);
    result.now = std::move(now);
    return true;
}

bool parse_amap_days(std::string_view body, Forecast &result)
{
    json::ObjectIterator forecasts(member(body, "forecasts"));
    std::string_view forecast, item;
    if (!forecasts.next(&forecast)) return false;
    json::ObjectIterator casts(member(forecast, "casts"));
    constexpr size_t amap_days = 3;
    for (size_t index = 0; index < amap_days && result.days_used < amap_days && casts.next(&item); ++index) {
        Day day;
        day.date = date(item, "date");
        const auto daytime = amap_number(item, "daytemp", -110, 70);
        const auto night = amap_number(item, "nighttemp", -110, 70);
        if (day.date.empty() || !std::isfinite(daytime) || !std::isfinite(night)) continue;
        day.low = std::min(daytime, night);
        day.high = std::max(daytime, night);
        day.icon = amap_icon(field(item, "dayweather"));
        result.days[result.days_used++] = std::move(day);
    }
    return result.days_used != 0;
}

bool parse_amap_cities(std::string_view body, std::vector<City> &result)
{
    const auto districts = member(body, "districts");
    if (!districts.starts_with('[')) return false;
    json::ObjectIterator matches(districts);
    std::string_view item, child;
    while (result.size() < city_limit && matches.next(&item)) {
        add_amap_city(item, {}, result);
        json::ObjectIterator children(member(item, "districts"));
        const auto parent = field(item, "name");
        while (result.size() < city_limit && children.next(&child))
            add_amap_city(child, parent, result);
    }
    return true;
}
} // namespace weather
