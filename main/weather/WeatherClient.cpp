#include "weather/Weather.h"

#include "map/AmapClient.h"

#include "wifi/WifiRequestPowerGuard.h"
#include "time/network_time.h"
#include "time/time_basis.h"
#include "wifi/wifi_setting.h"
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lgfx/utility/lgfx_miniz.h>
#include <nvs.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <new>

namespace weather {
namespace {
constexpr char tag[] = "WEATHER";
constexpr char settings[] = "qweather";
constexpr size_t response_limit = 64 * 1024;
constexpr uint32_t psram = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
constexpr int64_t qweather_request_interval_us = 1'500'000;
constexpr int64_t qweather_min_backoff_us = 60'000'000;
constexpr int64_t qweather_max_backoff_us = 900'000'000;
std::mutex request_mutex;
int64_t next_qweather_request_us = 0;
int64_t qweather_retry_after_us = 0, qweather_backoff_us = 0;

struct RequestTimes {
    struct ForecastTime {
        std::string location;
        int64_t after = 0;
    };
    int64_t search_interval, forecast_interval;
    int64_t search_after = 0;
    std::array<ForecastTime, city_limit> forecasts{};
};
RequestTimes qweather_requests{5'000'000, 120'000'000};
RequestTimes amap_requests{2'000'000, 30'000'000};

std::string read_setting(const char *key, size_t limit)
{
    nvs_handle_t nvs;
    if (nvs_open(settings, NVS_READONLY, &nvs) != ESP_OK) return {};
    size_t size = 0;
    std::string value;
    if (nvs_get_str(nvs, key, nullptr, &size) == ESP_OK && size > 1 && size <= limit + 1) {
        value.resize(size);
        if (nvs_get_str(nvs, key, value.data(), &size) == ESP_OK) value.resize(size - 1);
        else value.clear();
    }
    nvs_close(nvs);
    return value;
}

bool write_setting(const char *key, const std::string &value)
{
    nvs_handle_t nvs;
    if (nvs_open(settings, NVS_READWRITE, &nvs) != ESP_OK) return false;
    auto result = nvs_set_str(nvs, key, value.c_str());
    if (result == ESP_OK) result = nvs_commit(nvs);
    nvs_close(nvs);
    return result == ESP_OK;
}

struct Free {
    void operator()(void *p) const { heap_caps_free(p); }
};
struct Response {
    std::unique_ptr<uint8_t, Free> bytes;
    size_t size = 0;
    Error error = Error::Service;
    std::string_view body() const
    {
        return bytes && size ? std::string_view(reinterpret_cast<const char *>(bytes.get()), size)
                             : std::string_view{};
    }
};

uint32_t read_le32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

bool unpack_gzip(Response &response)
{
    const auto *data = response.bytes.get();
    if (response.size < 2 || data[0] != 0x1f || data[1] != 0x8b) return true;
    if (response.size < 18 || data[2] != 8 || (data[3] & 0xe0)) return false;
    const auto *trailer = data + response.size - 8;
    const uint32_t decoded_size = read_le32(trailer + 4);
    if (!decoded_size || decoded_size > response_limit) return false;

    const unsigned flags = data[3];
    const auto *deflate = data + 10;
    if (flags & 4) {
        if (trailer - deflate < 2) return false;
        const size_t extra = size_t(deflate[0]) | size_t(deflate[1]) << 8;
        deflate += 2;
        if (extra > size_t(trailer - deflate)) return false;
        deflate += extra;
    }
    for (unsigned flag : {8u, 16u}) {
        if (!(flags & flag)) continue;
        while (deflate < trailer && *deflate) ++deflate;
        if (deflate == trailer) return false;
        ++deflate;
    }
    if (flags & 2) {
        if (trailer - deflate < 2) return false;
        deflate += 2;
    }

    std::unique_ptr<uint8_t, Free> output(static_cast<uint8_t *>(heap_caps_malloc(decoded_size, psram)));
    std::unique_ptr<lgfx_tinfl_decompressor, Free> decoder(static_cast<lgfx_tinfl_decompressor *>(
        heap_caps_malloc(sizeof(lgfx_tinfl_decompressor), psram)));
    if (!output || !decoder || deflate >= trailer) return false;
    lgfx_tinfl_init(decoder.get());
    size_t compressed = trailer - deflate, written = decoded_size;
    const auto status = lgfx_tinfl_decompress(decoder.get(), deflate, &compressed, output.get(),
        output.get(), &written, TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (status != TINFL_STATUS_DONE || written != decoded_size ||
        lgfx_mz_crc32(0, output.get(), written) != read_le32(trailer)) return false;
    response.bytes = std::move(output);
    response.size = written;
    return true;
}

Response get(const Config &config, const std::string &authorization, const std::string &path,
             const Job &job, int timeout_ms = 6500)
{
    Response response;
    const std::string url = "https://" + config.host + path;
    esp_http_client_config_t options{};
    options.url = url.c_str();
    options.timeout_ms = timeout_ms;
    options.buffer_size = 2048;
    options.buffer_size_tx = 1024;
    options.crt_bundle_attach = esp_crt_bundle_attach;
    options.disable_auto_redirect = true;
    const auto deleter = [](esp_http_client_handle_t client) { esp_http_client_cleanup(client); };
    std::unique_ptr<esp_http_client, decltype(deleter)> client(esp_http_client_init(&options), deleter);
    if (!client || job.cancelled.load()) return response;
    if (esp_http_client_set_header(client.get(), "Authorization", authorization.c_str()) != ESP_OK ||
        esp_http_client_set_header(client.get(), "Accept-Encoding", "gzip") != ESP_OK ||
        esp_http_client_set_header(client.get(), "Connection", "close") != ESP_OK) return response;
    while (esp_timer_get_time() < next_qweather_request_us) {
        if (job.cancelled.load()) return response;
        vTaskDelay(pdMS_TO_TICKS(25) + 1);
    }
    if (job.cancelled.load()) return response;
    next_qweather_request_us = esp_timer_get_time() + qweather_request_interval_us;
    if (esp_http_client_open(client.get(), 0) != ESP_OK) {
        response.error = Error::Network;
        return response;
    }
    const int64_t length = esp_http_client_fetch_headers(client.get());
    const int status = esp_http_client_get_status_code(client.get());
    ESP_LOGI(tag, "request status=%d", status);
    if (status == 401 || status == 403) response.error = Error::Credentials;
    else if (status == 402 || status == 429) response.error = Error::Quota;
    if (status == 429) {
        qweather_backoff_us = std::clamp(qweather_backoff_us * 2,
                                         qweather_min_backoff_us, qweather_max_backoff_us);
        qweather_retry_after_us = esp_timer_get_time() + qweather_backoff_us;
    } else if (status == 200) {
        qweather_backoff_us = 0;
        qweather_retry_after_us = 0;
    }
    if (status == 404 && job.kind == Job::Kind::Search) {
        response.error = Error::None; // City lookup reports no matches as 404.
        return response;
    }
    if (status != 200 || length > int64_t(response_limit) ||
        (length < 0 && !esp_http_client_is_chunked_response(client.get()))) return response;

    const size_t capacity = length > 0 ? size_t(length) : response_limit;
    response.bytes.reset(static_cast<uint8_t *>(heap_caps_malloc(capacity, psram)));
    if (!response.bytes) return response;
    const int64_t deadline = esp_timer_get_time() + 12000000;
    while (response.size < capacity) {
        if (job.cancelled.load() || esp_timer_get_time() >= deadline) return response;
        const int got = esp_http_client_read(client.get(),
            reinterpret_cast<char *>(response.bytes.get() + response.size),
            std::min<size_t>(2048, capacity - response.size));
        if (got < 0) return response;
        if (got == 0) break;
        response.size += size_t(got);
    }
    if (!response.size || !esp_http_client_is_complete_data_received(client.get()) ||
        (length > 0 && response.size != size_t(length))) return response;
    client.reset(); // Release TLS before allocating the decompressor.
    if (unpack_gzip(response)) response.error = Error::None;
    return response;
}

struct Work {
    std::shared_ptr<Job> job;
    Config config;
    std::string language;
};

bool take_request_slot(const Work &work)
{
    auto &times = work.config.source == Source::Amap ? amap_requests : qweather_requests;
    const auto &job = *work.job;
    const auto now = esp_timer_get_time();
    if (job.kind == Job::Kind::Search) {
        if (now < times.search_after) return false;
        times.search_after = now + times.search_interval;
        return true;
    }
    const auto location = job.place.adcode.empty()
        ? job.place.longitude + ',' + job.place.latitude : job.place.adcode;
    auto &recent = times.forecasts;
    auto slot = std::find_if(recent.begin(), recent.end(), [&](const auto &entry) {
        return entry.location == location;
    });
    if (slot == recent.end()) {
        slot = std::min_element(recent.begin(), recent.end(), [](const auto &a, const auto &b) {
            return a.after < b.after;
        });
    } else if (now < slot->after) return false;
    *slot = {location, now + times.forecast_interval};
    return true;
}

void fetch(Work &work, const std::string &authorization)
{
    auto &job = *work.job;
    if (job.kind == Job::Kind::Search) {
        const auto response = get(work.config, authorization, "/geo/v2/city/lookup?number=8&lang=" +
            work.language + "&location=" + encode_query(job.query), job);
        job.error = response.error;
        if (job.error == Error::None && !response.body().empty() && !parse_cities(response.body(), job.cities))
            job.error = Error::Service;
        return;
    }
    const auto location = "/" + job.place.latitude + "/" + job.place.longitude +
        "?localTime=true&lang=" + work.language;
    const struct Endpoint {
        const char *path;
        const char *limit;
        bool (*parse)(std::string_view, Forecast &);
    } endpoints[] = {
        {"current", "", parse_now}, {"hourly", "&hours=24", parse_hours}, {"daily", "&days=7", parse_days},
    };
    for (const auto &endpoint : endpoints) {
        if (job.cancelled.load()) return;
        const auto response = get(work.config, authorization, std::string("/weather/v1/") + endpoint.path +
                                  location + endpoint.limit, job);
        if (response.error == Error::None && endpoint.parse(response.body(), job.forecast)) continue;
        job.error = response.error == Error::None ? Error::Service : response.error;
        if (job.error == Error::Credentials || job.error == Error::Quota || job.error == Error::Network) return;
    }

    if (!job.cancelled.load() && job.forecast.available()) {
        // The air quality endpoint accepts at most two fractional digits.
        char coordinates[32];
        std::snprintf(coordinates, sizeof(coordinates), "%.2f/%.2f",
                      std::strtod(job.place.latitude.c_str(), nullptr),
                      std::strtod(job.place.longitude.c_str(), nullptr));
        const auto response = get(work.config, authorization,
            std::string("/airquality/v1/current/") + coordinates + "?lang=" + work.language, job, 3500);
        if (response.error == Error::None) job.forecast.air_quality = parse_air_quality(response.body());
        if (job.forecast.air_quality.empty() && !job.cancelled.load())
            ESP_LOGI(tag, "air quality unavailable: error=%d", int(response.error));
    }
}

void fetch_amap(Work &work)
{
    auto &job = *work.job;
    AmapClient client;
    const auto key = "&key=" + encode_query(work.config.amap_key);
    auto request = [&](const std::string &path, const auto &parse) {
        Error error = Error::Service;
        std::string transport_error;
        const bool received = client.fetch_api_json(path + key, 32 * 1024, &job.cancelled,
            [&](std::string_view body) {
                error = amap_response_error(body);
                if (error == Error::None && !parse(body)) error = Error::Service;
            }, transport_error);
        return received ? error : Error::Network;
    };

    if (job.kind == Job::Kind::Search) {
        job.error = request("/v3/config/district?extensions=base&subdistrict=1&keywords=" +
                            encode_query(job.query), [&](std::string_view body) {
            return parse_amap_cities(body, job.cities);
        });
        return;
    }

    const auto location = "/v3/weather/weatherInfo?city=" + job.place.adcode + "&extensions=";
    job.error = request(location + "base", [&](std::string_view body) {
        return parse_amap_now(body, job.forecast);
    });
    if (job.cancelled.load() || (job.error != Error::None && job.error != Error::Service)) return;
    const auto forecast_error = request(location + "all", [&](std::string_view body) {
        return parse_amap_days(body, job.forecast);
    });
    if (forecast_error != Error::None) job.error = forecast_error;
}

void worker(void *argument)
{
    {
        std::unique_ptr<Work> work(static_cast<Work *>(argument));
        auto &job = *work->job;
        std::unique_lock<std::mutex> lock(request_mutex, std::try_to_lock);
        if (!lock.owns_lock()) job.error = Error::Busy;
        else if (!job.cancelled.load() && work->config.source == Source::QWeather &&
                 esp_timer_get_time() < qweather_retry_after_us) job.error = Error::Quota;
        else if (!job.cancelled.load()) {
            const bool connected = wifi_setting_is_connected();
            if (!connected && wifi_setting_connect_saved(8000) != ESP_OK) job.error = Error::Network;
            else if (!job.cancelled.load() && work->config.source == Source::Amap) {
                if (take_request_slot(*work)) fetch_amap(*work);
                else job.error = Error::Busy;
            } else if (!job.cancelled.load()) {
                wifi::RequestPowerGuard awake(tag, wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_WIFI);
                if (!time_basis_system_clock_valid()) network_time_sync(5000);
                if (!time_basis_system_clock_valid()) job.error = Error::Clock;
                else if (!job.cancelled.load()) {
                    const auto token = make_jwt(work->config, std::time(nullptr));
                    if (token.empty()) job.error = Error::Credentials;
                    else if (take_request_slot(*work)) fetch(*work, "Bearer " + token);
                    else job.error = Error::Busy;
                }
            }
            const char *release = "kept";
            if (!connected) release = esp_err_to_name(wifi_setting_release());
            ESP_LOGI(tag, "network cleanup: cancelled=%u wifi_release=%s",
                     unsigned(job.cancelled.load()), release);
        }
        // UI navigation waits for both TLS cleanup and the Wi-Fi handoff.
        job.done.store(true, std::memory_order_release);
    }
    vTaskDelete(nullptr);
}
} // namespace

Config load_config()
{
    const auto record = read_setting("credentials", host_limit + 3 * id_limit + 68);
    Config result;
    if (read_setting("source", 4) == "amap") {
        result.source = Source::Amap;
        AmapConfig config;
        if (amap_config_load(&config)) result.amap_key = std::move(config.api_key);
    }
    std::string *fields[] = {&result.host, &result.key_id, &result.developer_id, &result.project_id, &result.private_key};
    size_t begin = 0;
    for (size_t i = 0; i < 4; ++i) {
        const auto end = record.find('\n', begin);
        if (end == std::string::npos) return result;
        *fields[i] = record.substr(begin, end - begin);
        begin = end + 1;
    }
    *fields[4] = record.substr(begin);
    return result;
}

Place load_place(Source source)
{
    const auto entry = read_setting(source == Source::Amap ? "amap_place" : "place", 114);
    const auto first = entry.find('\n');
    if (first == std::string::npos) return {};
    if (source == Source::Amap) {
        Place place{entry.substr(first + 1), {}, {}, entry.substr(0, first)};
        return place.valid(source) ? place : Place{};
    }
    const auto second = entry.find('\n', first + 1);
    if (second == std::string::npos) return {};
    Place place{entry.substr(second + 1), entry.substr(0, first), entry.substr(first + 1, second - first - 1), {}};
    return place.valid(source) ? place : Place{};
}

bool save_config(const Config &config)
{
    if ((!config.host.empty() && !valid_host(config.host)) ||
        (!config.key_id.empty() && !valid_id(config.key_id)) ||
        (!config.developer_id.empty() && !valid_id(config.developer_id)) ||
        (!config.project_id.empty() && !valid_id(config.project_id)) ||
        (!config.private_key.empty() && !valid_private_key(config.private_key))) return false;
    return write_setting("credentials", config.host + '\n' + config.key_id + '\n' + config.developer_id +
        '\n' + config.project_id + '\n' + config.private_key);
}

bool save_source(Source source)
{
    return write_setting("source", source == Source::Amap ? "amap" : "q");
}

bool save_place(const Place &place, Source source)
{
    if (!place.valid(source)) return false;
    if (source == Source::Amap)
        return write_setting("amap_place", place.adcode + '\n' + place.name);
    return write_setting("place", place.latitude + '\n' + place.longitude + '\n' + place.name);
}

bool start(const std::shared_ptr<Job> &job, const Config &config, const char *language)
{
    if (!config.ready() || (job->kind == Job::Kind::Forecast && !job->place.valid(config.source))) return false;
    auto *work = new (std::nothrow) Work{job, config, language};
    if (!work) return false;
    // The network startup/release path can touch NVS and needs an internal stack.
    if (xTaskCreate(worker, "weather_http", 10240, work, 3, nullptr) == pdPASS) return true;
    delete work;
    return false;
}
} // namespace weather
