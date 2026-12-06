#include "deepseek/DeepSeekClient.h"

#include "modem/cellular_network.h"
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
#include "boards/MyPaperS31/cellular/TcpHandshakeTrace.h"
#endif

#include "utils/Json.h"
#include "wifi/wifi_setting.h"
#include "wifi/WifiRequestPowerGuard.h"
#include "wifi/PublicIpv4Dns.h"

#include <esp_crt_bundle.h>
#include <esp_err.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <lwip/inet.h>
#include <esp_timer.h>
#include <esp_tls_errors.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <memory>
#include <type_traits>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>

namespace {

constexpr const char *TAG = "DEEPSEEK_API";
constexpr int HTTP_TIMEOUT_MS = 30000;
#if CONFIG_IDF_TARGET_ESP32S31
constexpr int CELLULAR_CONNECT_TIMEOUT_MS = 10000;
constexpr int CELLULAR_ALTERNATE_TIMEOUT_MS = 6000;
#endif
// A 4 MiB source image expands to about 5.34 MiB in Base64, so request
// budgeting includes the expansion even though encoding is streamed.
constexpr size_t MAX_REQUEST_BYTES = 6 * 1024 * 1024;
constexpr size_t MAX_INLINE_IMAGE_BYTES = 4 * 1024 * 1024;
constexpr size_t MAX_RESPONSE_BYTES = 256 * 1024;

class WifiShutdownGuard {
public:
    ~WifiShutdownGuard() { wifi_setting_release(); }
};

struct ConnectionTrace {
    const char *operation = "";
    unsigned attempt = 0;
    int64_t begin_us = 0;
    bool connected = false;
    std::string tls_host; // ESP-TLS keeps this pointer until client cleanup.
};

esp_err_t connection_event(esp_http_client_event_t *event)
{
    auto *trace = static_cast<ConnectionTrace *>(event->user_data);
    if (trace && event->event_id == HTTP_EVENT_ON_CONNECTED) {
        trace->connected = true;
        esp_http_client_set_timeout_ms(event->client, HTTP_TIMEOUT_MS);
        ESP_LOGI(TAG, "%s connected: attempt=%u DNS/TCP/TLS=%lld ms", trace->operation,
                 trace->attempt, static_cast<long long>((esp_timer_get_time()-trace->begin_us)/1000));
    }
    return ESP_OK;
}

struct TransportFailure {
    esp_err_t tls_error = ESP_OK;
    int tls = 0, flags = 0, socket_error = 0;
};

TransportFailure log_transport_failure(esp_http_client_handle_t client, esp_err_t error,
                                       const ConnectionTrace &trace, const char *stage)
{
    TransportFailure failure;
    failure.socket_error = esp_http_client_get_errno(client);
    const auto tls_error = esp_http_client_get_and_clear_last_tls_error(client, &failure.tls,
                                                                       &failure.flags);
    failure.tls_error = tls_error;
    if (!trace.connected) {
        if (tls_error == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME) stage = "dns";
        else if (tls_error == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST) stage = "tcp-connect";
        else if (tls_error == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT) stage = "connect-timeout";
    }
    ESP_LOGW(TAG, "%s failed: stage=%s attempt=%u time=%lld ms connected=%d error=%s tls_error=0x%x tls=%d flags=0x%x errno=%d",
             trace.operation, stage, trace.attempt,
             static_cast<long long>((esp_timer_get_time()-trace.begin_us)/1000), trace.connected,
             esp_err_to_name(error), unsigned(tls_error), failure.tls, failure.flags, failure.socket_error);
    return failure;
}

bool retryable_connect(esp_err_t error, const TransportFailure &failure)
{
    // No retry for trust/verification, allocation or protocol errors. EOF,
    // close-notify and timeout can result from a transient CDN/link disconnect.
    return failure.flags == 0 &&
        (failure.tls == -0x7280 || failure.tls == -0x7880 || failure.tls == -0x6800 ||
         (failure.tls == 0 && (error == ESP_ERR_HTTP_CONNECT || error == ESP_ERR_TIMEOUT ||
                              error == ESP_ERR_HTTP_WRITE_DATA)));
}

#if CONFIG_IDF_TARGET_ESP32S31
std::string_view ipv4_https_host(std::string_view url)
{
    constexpr std::string_view scheme = "https://";
    if (!url.starts_with(scheme)) return {};
    url.remove_prefix(scheme.size());
    const auto slash = url.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash > 253) return {};
    const auto host = url.substr(0, slash);
    if (host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") !=
        std::string_view::npos) return {};
    return host;
}

bool use_public_dns_for(std::string_view host)
{
    // Keep customer-defined service domains on the configured DNS resolver.
    return host == "api.deepseek.com" || host == "tokenhub.tencentmaas.com" ||
           host == "dashscope.aliyuncs.com";
}

std::string system_ipv4(const char *host, const char *operation)
{
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *result = nullptr;
    const auto began = esp_timer_get_time();
    const int err = getaddrinfo(host, nullptr, &hints, &result);
    char ip[INET_ADDRSTRLEN] = {};
    if (err == 0 && result && result->ai_addrlen >= sizeof(sockaddr_in)) {
        const auto *addr = reinterpret_cast<const sockaddr_in *>(result->ai_addr);
        inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip));
    }
    if (result) freeaddrinfo(result);
    ESP_LOGI(TAG, "%s system DNS: host=%s IPv4=%s result=%d time=%lld ms",
             operation, host, *ip ? ip : "none", err,
             static_cast<long long>((esp_timer_get_time() - began) / 1000));
    return ip;
}
#endif

esp_http_client_handle_t open_connection(const std::string &api_key, AiProtocol protocol, bool streaming,
                                         const char *url,
                                         esp_http_client_method_t method, size_t body_bytes,
                                         const std::atomic_bool *cancel, ConnectionTrace *trace,
                                         DeepSeekClientResult *result)
{
    const bool cellular = wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_CELLULAR;
    unsigned attempts = 2;
#if CONFIG_IDF_TARGET_ESP32S31
    if (cellular) trace->tls_host = ipv4_https_host(url);
    const bool public_dns_allowed = cellular && use_public_dns_for(trace->tls_host);
    std::string primary_ip;
    std::vector<std::string> alternatives;
    bool try_public_dns = false;
    if (public_dns_allowed) attempts = 3;
#endif
    for (unsigned attempt = 1; attempt <= attempts; ++attempt) {
        if (cancel && *cancel) { result->canceled = true; result->error = "Canceled"; return nullptr; }
        trace->attempt = attempt;
        trace->begin_us = esp_timer_get_time();
        trace->connected = false;
        esp_http_client_config_t http_config = {};
        http_config.url = url;
        http_config.method = method;
        http_config.timeout_ms = HTTP_TIMEOUT_MS;
        auto *route = esp_netif_get_default_netif();
        const char *route_key = route ? esp_netif_get_ifkey(route) : "none";
#if CONFIG_IDF_TARGET_ESP32S31
        struct ifreq interface_name{};
        std::string numeric_url;
#endif
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
        uint32_t handshake_peer = 0;
#endif
        if (cellular) {
            const bool online = cellular_network_is_online();
            auto *netif = route;
#if CONFIG_IDF_TARGET_ESP32S31
            netif = esp_netif_get_handle_from_ifkey("S31_NT26");
#endif
            esp_netif_ip_info_t ip{};
            const bool ready = netif && esp_netif_is_netif_up(netif) &&
                esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0;
            ESP_LOGI(TAG, "%s 4G link: online=%d ready=%d route=%s interface=%s ip=" IPSTR " gateway=" IPSTR,
                     trace->operation, online, ready, route_key, netif ? esp_netif_get_ifkey(netif) : "none",
                     IP2STR(&ip.ip), IP2STR(&ip.gw));
#if CONFIG_IDF_TARGET_ESP32S31
            if (!online || !ready ||
                esp_netif_get_netif_impl_name(netif, interface_name.ifr_name) != ESP_OK) {
                result->error = "4G connection failed";
                return nullptr;
            }
            http_config.if_name = &interface_name;
            http_config.timeout_ms = CELLULAR_CONNECT_TIMEOUT_MS;
            if (!trace->tls_host.empty()) {
                if (attempt == 1) primary_ip = system_ipv4(trace->tls_host.c_str(), trace->operation);
                std::string ip = primary_ip;
                if (try_public_dns && attempt == 2) {
                    const auto dns = [&] {
#if CONFIG_MYPAPER_S31_CELLULAR
                        const nt26::TcpHandshakeTrace trace_dns(inet_addr("223.5.5.5"));
#endif
                        return wifi::resolve_public_ipv4(trace->tls_host, primary_ip, cancel, &interface_name);
                    }();
                    ESP_LOGI(TAG, "%s public DNS: host=%s alternate=%s candidates=%u status=%d err=%s",
                             trace->operation, trace->tls_host.c_str(),
                             dns.addresses.empty() ? "none" : dns.addresses.front().c_str(),
                             unsigned(dns.addresses.size()), dns.http_status, esp_err_to_name(dns.error));
                    alternatives = dns.addresses;
                }
                if (attempt >= 2 && attempt - 2 < alternatives.size()) {
                    ip = alternatives[attempt - 2];
                    http_config.timeout_ms = CELLULAR_ALTERNATE_TIMEOUT_MS;
                }
                if (cancel && *cancel) {
                    result->canceled = true; result->error = "Canceled"; return nullptr;
                }
                if (ip.empty()) {
                    if (attempt == 1 && public_dns_allowed) {
                        try_public_dns = true;
                        continue;
                    }
                    result->error = "HTTPS request failed: DNS";
                    return nullptr;
                }
                const auto path = std::string_view(url).substr(sizeof("https://") - 1 + trace->tls_host.size());
                numeric_url = "https://" + ip + std::string(path);
                http_config.url = numeric_url.c_str();
                http_config.common_name = trace->tls_host.c_str();
#if CONFIG_MYPAPER_S31_CELLULAR
                handshake_peer = inet_addr(ip.c_str());
#endif
                ESP_LOGI(TAG, "%s 4G target: host=%s IPv4=%s port=443",
                         trace->operation, trace->tls_host.c_str(), ip.c_str());
            }
#endif
        } else {
            wifi_ap_record_t ap{};
            wifi_ps_type_t ps = WIFI_PS_NONE;
            const auto sta = esp_wifi_sta_get_ap_info(&ap);
            const auto ps_error = esp_wifi_get_ps(&ps);
            ESP_LOGI(TAG, "%s Wi-Fi link: route=%s STA=%s rssi=%d ps=%d/%s",
                     trace->operation, route_key, esp_err_to_name(sta), int(ap.rssi), int(ps),
                     esp_err_to_name(ps_error));
        }
        ESP_LOGI(TAG, "%s connect: transport=%s attempt=%u/%u timeout=%d ms IPv4 TLS1.2 HTTP/1.1 internal=%u largest=%u PSRAM=%u",
                 trace->operation, cellular ? "4G" : "Wi-Fi", attempt, attempts, http_config.timeout_ms,
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
        http_config.crt_bundle_attach = esp_crt_bundle_attach;
        http_config.user_agent = "MyPaper AI";
        http_config.disable_auto_redirect = true;
        http_config.addr_type = HTTP_ADDR_TYPE_INET;
        http_config.tls_version = ESP_HTTP_CLIENT_TLS_VER_TLS_1_2;
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MBEDTLS_SSL_ALPN
        static const char *protocols[] = {"http/1.1", nullptr};
        http_config.alpn_protos = protocols;
#endif
        http_config.buffer_size = 4096;
        http_config.buffer_size_tx = 4096;
        http_config.event_handler = connection_event;
        http_config.user_data = trace;
        auto client = esp_http_client_init(&http_config);
        if (!client) { result->error = "Failed to create HTTPS client"; return nullptr; }
        esp_err_t auth_result = http_config.common_name
            ? esp_http_client_set_header(client, "Host", http_config.common_name) : ESP_OK;
        if (auth_result == ESP_OK && protocol == AiProtocol::Messages) {
            auth_result = esp_http_client_set_header(client, "x-api-key", api_key.c_str());
            if (auth_result == ESP_OK) {
                auth_result = esp_http_client_set_header(client, "anthropic-version", "2023-06-01");
            }
        } else if (auth_result == ESP_OK) {
            const std::string authorization = "Bearer " + api_key;
            auth_result = esp_http_client_set_header(client, "Authorization", authorization.c_str());
        }
        if (auth_result == ESP_OK && protocol == AiProtocol::DashScopeAsr) {
            auth_result = esp_http_client_set_header(client, "X-DashScope-SSE", "disable");
        }
        if (auth_result != ESP_OK) {
            ESP_LOGW(TAG, "%s authentication header setup failed: %s",
                     trace->operation, esp_err_to_name(auth_result));
            result->error = std::string("HTTPS request failed: ") + esp_err_to_name(auth_result);
            esp_http_client_cleanup(client);
            return nullptr;
        }
        esp_http_client_set_header(client, "Connection", "close");
        if (method == HTTP_METHOD_POST) {
            esp_http_client_set_header(client, "Content-Type", "application/json");
            esp_http_client_set_header(client, "Accept", streaming ? "text/event-stream" : "application/json");
        }
        const auto err = [&] {
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
            const nt26::TcpHandshakeTrace trace_tcp(handshake_peer);
#endif
            return esp_http_client_open(client, static_cast<int>(body_bytes));
        }();
        if (err == ESP_OK) { result->error.clear(); return client; }
        const auto failure = log_transport_failure(client, err, *trace,
                                                   trace->connected ? "request-headers" : "connect/TLS");
        result->error = std::string("HTTPS request failed: ") + esp_err_to_name(err);
        esp_http_client_cleanup(client);
        if (attempt == attempts || !retryable_connect(err, failure)) return nullptr;
#if CONFIG_IDF_TARGET_ESP32S31
        const bool tcp_failure = !trace->connected &&
            (failure.tls_error == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST ||
             failure.tls_error == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT);
        if (attempt == 1) try_public_dns = public_dns_allowed && tcp_failure;
        if (attempt == 2 && (!tcp_failure || alternatives.size() < 2)) return nullptr;
#endif
        // open() only connects and sends headers; the chat body is sent by the
        // caller after this succeeds. Never replay a body or an active stream.
        ESP_LOGW(TAG, "%s reconnecting before request body; no chat replay", trace->operation);
        for (unsigned waited=0; waited<300; waited+=20) {
            if (cancel && *cancel) { result->canceled=true; result->error="Canceled"; return nullptr; }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    return nullptr;
}

std::string json_escape(const std::string &value)
{
    std::string out;
    out.reserve(value.size() + 32);
    char escaped[7];
    for (unsigned char c : value) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                snprintf(escaped, sizeof(escaped), "\\u%04x", c);
                out += escaped;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

const char *image_mime_type(const std::string &path)
{
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return nullptr;
    std::string ext = path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".png") return "image/png";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    return nullptr;
}

void base64_triplet(const uint8_t *bytes, size_t count, char *encoded)
{
    static constexpr char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const unsigned first = bytes[0];
    const unsigned second = count > 1 ? bytes[1] : 0;
    const unsigned third = count > 2 ? bytes[2] : 0;
    encoded[0] = table[first >> 2];
    encoded[1] = table[((first & 3) << 4) | (second >> 4)];
    encoded[2] = count > 1 ? table[((second & 15) << 2) | (third >> 6)] : '=';
    encoded[3] = count > 2 ? table[third & 63] : '=';
}

struct RequestMessage {
    const DeepSeekMessage *message = nullptr;
    const char *image_mime = nullptr;
    size_t image_bytes = 0;
    size_t body_bytes = 0;
};

struct ChatRequest {
    std::string prefix;
    std::string suffix;
    std::vector<RequestMessage> messages; // Newest first, sent in reverse order.
    size_t body_bytes = 0;
    bool has_system_message = false;
};

template <typename Write>
bool write_json_string(std::string_view value, const Write &write)
{
    if (!write("\"")) return false;
    static constexpr char hex[] = "0123456789abcdef";
    size_t start = 0;
    for (size_t i = 0; i < value.size(); ++i) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c >= 0x20 && c != '\\' && c != '"') continue;
        if (!write(value.substr(start, i - start))) return false;
        switch (c) {
        case '\n': if (!write("\\n")) return false; break;
        case '\r': if (!write("\\r")) return false; break;
        case '\t': if (!write("\\t")) return false; break;
        case '\\': if (!write("\\\\")) return false; break;
        case '"':  if (!write("\\\"")) return false; break;
        default: {
            const char escaped[] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
            if (!write({escaped, sizeof(escaped)})) return false;
            break;
        }
        }
        start = i + 1;
    }
    return write(value.substr(start)) && write("\"");
}

template <typename Write, typename Image>
bool write_message(const RequestMessage &item, AiProtocol protocol, const Write &write, const Image &image)
{
    const auto &message = *item.message;
    if (!write("{\"role\":") || !write_json_string(message.role, write) || !write(",\"content\":")) {
        return false;
    }
    if (!item.image_mime) return write_json_string(message.content, write) && write("}");

    if (protocol == AiProtocol::Messages) {
        return write("[{\"type\":\"text\",\"text\":") && write_json_string(message.content, write) &&
               write("},{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":\"") &&
               write(item.image_mime) && write("\",\"data\":\"") && image(item) && write("\"}}]}");
    }
    if (protocol == AiProtocol::Responses) {
        return write("[{\"type\":\"input_text\",\"text\":") && write_json_string(message.content, write) &&
               write("},{\"type\":\"input_image\",\"image_url\":\"data:") &&
               write(item.image_mime) && write(";base64,") && image(item) && write("\"}]}");
    }
    return write("[{\"type\":\"text\",\"text\":") && write_json_string(message.content, write) &&
           write("},{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:") &&
           write(item.image_mime) && write(";base64,") && image(item) && write("\"}}]}");
}

bool plan_chat_request(const AiModelConfig &model, bool thinking,
                       const std::vector<DeepSeekMessage> &messages,
                       const std::string &instructions, unsigned max_output_tokens,
                       ChatRequest *request, std::string *error)
{
    auto &prefix = request->prefix;
    auto &suffix = request->suffix;
    prefix = "{\"model\":\"" + json_escape(model.id) + "\"";
    if (!instructions.empty() && model.protocol != AiProtocol::Chat) {
        prefix += model.protocol == AiProtocol::Responses ? ",\"instructions\":\"" : ",\"system\":\"";
        prefix += json_escape(instructions) + "\"";
    }
    prefix += model.protocol == AiProtocol::Responses ? ",\"input\":[" : ",\"messages\":[";
    request->has_system_message = !instructions.empty() && model.protocol == AiProtocol::Chat;
    if (request->has_system_message) {
        prefix += "{\"role\":\"system\",\"content\":\"" + json_escape(instructions) + "\"}";
    }

    if (model.provider == AiProvider::DeepSeek) {
        suffix = thinking
                     ? "],\"thinking\":{\"type\":\"enabled\"},\"reasoning_effort\":\"high\","
                     : "],\"thinking\":{\"type\":\"disabled\"},";
        suffix += "\"stream\":true,\"max_tokens\":";
    } else {
        suffix = "]";
        const bool hunyuan_translation = !instructions.empty() && !thinking &&
            model.provider == AiProvider::Tencent && (model.id == "hy4-flash" || model.id == "hy4");
        if (hunyuan_translation && model.protocol != AiProtocol::Responses) {
            suffix += ",\"thinking\":{\"type\":\"disabled\"}";
        }
        if (!instructions.empty() && !thinking && model.provider == AiProvider::Alibaba &&
            model.protocol == AiProtocol::Chat && model.id == "qwen-plus") {
            suffix += ",\"enable_thinking\":false";
        }
        suffix += model.protocol == AiProtocol::Responses ? ",\"stream\":false,\"max_output_tokens\":"
                                                          : ",\"stream\":false,\"max_tokens\":";
    }
    suffix += std::to_string(max_output_tokens) + "}";

    size_t used = prefix.size() + suffix.size();
    if (used >= MAX_REQUEST_BYTES) {
        *error = "Conversation is empty";
        return false;
    }
    for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
        RequestMessage item;
        item.message = &*it;
        if (!it->image_path.empty()) {
            if (!ai_supports_chat_image(model)) {
                *error = "This model does not accept images";
                return false;
            }
            item.image_mime = image_mime_type(it->image_path);
            struct stat st = {};
            if (!item.image_mime || stat(it->image_path.c_str(), &st) != 0 || st.st_size <= 0) {
                *error = "Attached image cannot be opened";
                return false;
            }
            if (static_cast<size_t>(st.st_size) > MAX_INLINE_IMAGE_BYTES) {
                *error = "Attached image exceeds the 4 MiB device limit";
                return false;
            }
            item.image_bytes = static_cast<size_t>(st.st_size);
        }
        const auto count = [&](std::string_view data) {
            item.body_bytes += data.size();
            return true;
        };
        const auto count_image = [&](const RequestMessage &attachment) {
            item.body_bytes += ((attachment.image_bytes + 2) / 3) * 4;
            return true;
        };
        write_message(item, model.protocol, count, count_image);
        const size_t separator = !request->messages.empty() || request->has_system_message;
        if (item.body_bytes + separator > MAX_REQUEST_BYTES - used) break;
        used += item.body_bytes + separator;
        request->messages.push_back(item);
    }
    if (!request->messages.empty() && request->messages.back().message->role == "assistant") {
        used -= request->messages.back().body_bytes +
                (request->messages.size() > 1 || request->has_system_message);
        request->messages.pop_back();
    }
    if (request->messages.empty()) {
        *error = "Conversation is empty";
        return false;
    }
    request->body_bytes = used;
    return true;
}

template <typename Write>
bool write_image(const RequestMessage &item, const Write &write, std::string *error)
{
    const std::unique_ptr<FILE, decltype(&fclose)> file(
        fopen(item.message->image_path.c_str(), "rb"), fclose);
    if (!file) {
        *error = "Attached image cannot be read";
        return false;
    }

    // The raw block is a multiple of three, so only the last block adds padding.
    uint8_t raw[768];
    char encoded[sizeof(raw) / 3 * 4];
    for (size_t remaining = item.image_bytes; remaining;) {
        const size_t count = std::min(remaining, sizeof(raw));
        if (fread(raw, 1, count, file.get()) != count) {
            *error = "Attached image read failed";
            return false;
        }
        size_t used = 0;
        for (size_t i = 0; i < count; i += 3) {
            base64_triplet(raw + i, std::min<size_t>(count - i, 3), encoded + used);
            used += 4;
        }
        if (!write({encoded, used})) return false;
        remaining -= count;
    }
    if (fgetc(file.get()) != EOF || ferror(file.get())) {
        *error = "Attached image read failed";
        return false;
    }
    return true;
}

bool send_chat_request(esp_http_client_handle_t client, const ChatRequest &request, AiProtocol protocol,
                       const std::atomic_bool *cancel, const ConnectionTrace &trace,
                       DeepSeekClientResult *result)
{
    char buffer[2048];
    size_t buffered = 0;
    const auto flush = [&] {
        size_t offset = 0;
        while (offset < buffered) {
            if (cancel && cancel->load()) {
                result->canceled = true;
                result->error = "Canceled";
                return false;
            }
            const int written = esp_http_client_write(client, buffer + offset, buffered - offset);
            if (written <= 0) {
                log_transport_failure(client, ESP_FAIL, trace, "request-body");
                result->error = std::string("HTTPS request failed: ") + esp_err_to_name(ESP_FAIL);
                return false;
            }
            offset += static_cast<size_t>(written);
        }
        buffered = 0;
        return true;
    };
    const auto write = [&](std::string_view data) {
        while (!data.empty()) {
            const size_t count = std::min(data.size(), sizeof(buffer) - buffered);
            std::memcpy(buffer + buffered, data.data(), count);
            buffered += count;
            data.remove_prefix(count);
            if (buffered == sizeof(buffer) && !flush()) return false;
        }
        return true;
    };
    const auto image = [&](const RequestMessage &item) {
        return write_image(item, write, &result->error);
    };
    if (!write(request.prefix)) return false;
    bool separator = request.has_system_message;
    for (auto it = request.messages.rbegin(); it != request.messages.rend(); ++it) {
        if (separator && !write(",")) return false;
        if (!write_message(*it, protocol, write, image)) return false;
        separator = true;
    }
    return write(request.suffix) && flush();
}

std::string chat_url(const AiProviderConfig &provider, const AiModelConfig &model)
{
    if (model.protocol == AiProtocol::Responses) return provider.base_url + "/responses";
    if (model.protocol == AiProtocol::Messages) {
        if (model.provider == AiProvider::Alibaba) {
            const auto path = provider.base_url.find('/', sizeof("https://") - 1);
            return provider.base_url.substr(0, path) + "/apps/anthropic/v1/messages";
        }
        return provider.base_url + "/messages";
    }
    return provider.base_url + "/chat/completions";
}

bool json_member_string(std::string_view object, const char *key, std::string *value)
{
    std::string_view raw;
    return app_json::member(object, key, &raw) && app_json::string(raw, value);
}

void write_le32(uint8_t *dest, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) dest[i] = static_cast<uint8_t>(value >> (8 * i));
}

template <typename Write>
bool upload_wav_base64(const int16_t *pcm, size_t samples, unsigned rate,
                       const Write &write)
{
    uint8_t header[] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0,
        1,0, 1,0, 0,0,0,0, 0,0,0,0, 2,0, 16,0, 'd','a','t','a', 0,0,0,0,
    };
    const size_t pcm_bytes = samples * sizeof(*pcm);
    write_le32(header + 4, 36 + pcm_bytes);
    write_le32(header + 24, rate);
    write_le32(header + 28, rate * sizeof(*pcm));
    write_le32(header + 40, pcm_bytes);

    // Complete the last header triplet with the first little-endian PCM byte.
    // Keep subsequent upload chunks divisible by three so Base64 padding only
    // appears at the end of the data URI.
    const auto *audio = reinterpret_cast<const uint8_t *>(pcm);
    char encoded[2048];
    size_t used = 0;
    for (size_t i = 0; i + 3 <= sizeof(header); i += 3) {
        base64_triplet(header + i, 3, encoded + used);
        used += 4;
    }
    const uint8_t junction[] = {header[42], header[43], audio[0]};
    base64_triplet(junction, 3, encoded + used);
    used += 4;
    for (size_t offset = 1; offset < pcm_bytes; offset += 3) {
        if (used == sizeof(encoded)) {
            if (!write(encoded, used)) return false;
            used = 0;
        }
        base64_triplet(audio + offset, std::min<size_t>(3, pcm_bytes - offset), encoded + used);
        used += 4;
    }
    return write(encoded, used);
}

void append_text_blocks(std::string_view message, const char *type, std::string *output)
{
    std::string_view content;
    if (!app_json::member(message, "content", &content)) return;
    app_json::ObjectIterator blocks(content);
    std::string_view block;
    while (blocks.next(&block)) {
        std::string kind;
        std::string text;
        if (json_member_string(block, "type", &kind) && kind == type &&
            json_member_string(block, "text", &text)) {
            *output += text;
        }
    }
}

void decode_cloud_reply(AiProtocol protocol, std::string_view json, DeepSeekClientResult *result)
{
    auto *content = &result->content;
    std::string reason;
    if (protocol == AiProtocol::Messages) {
        json_member_string(json, "stop_reason", &reason);
        result->truncated = reason == "max_tokens";
        if (reason == "refusal" || reason == "tool_use") {
            result->error = "Model response was interrupted";
            return;
        }
        append_text_blocks(json, "text", content);
        return;
    }
    std::string_view items;
    if (protocol == AiProtocol::Responses) {
        if (json_member_string(json, "status", &reason) && reason == "incomplete") {
            std::string_view details;
            if (app_json::member(json, "incomplete_details", &details) &&
                json_member_string(details, "reason", &reason) && reason != "max_output_tokens") {
                result->error = "Model response was interrupted";
                return;
            }
            result->truncated = true;
        }
        if (app_json::member(json, "output", &items)) {
            app_json::ObjectIterator output(items);
            std::string_view item;
            while (output.next(&item)) {
                std::string kind;
                if (json_member_string(item, "type", &kind) && kind == "message") {
                    append_text_blocks(item, "output_text", content);
                }
            }
        }
        if (content->empty()) json_member_string(json, "output_text", content);
    } else if (app_json::member(json, "choices", &items)) {
        app_json::ObjectIterator choices(items);
        std::string_view choice;
        std::string_view message;
        if (choices.next(&choice) && app_json::member(choice, "message", &message)) {
            json_member_string(choice, "finish_reason", &reason);
            result->truncated = reason == "length";
            if (reason == "content_filter" || reason == "tool_calls") {
                result->error = "Model response was interrupted";
                return;
            }
            if (!json_member_string(message, "content", content)) {
                append_text_blocks(message, "text", content);
            }
        }
    }
}

bool tencent_request_id(std::string_view value)
{
    if (value.size() != 36) return false;
    for (size_t i = 0; i < value.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (value[i] != '-') return false;
        } else if (!std::isxdigit(static_cast<unsigned char>(value[i]))) {
            return false;
        }
    }
    return true;
}

void read_tencent_auth_error(esp_http_client_handle_t client, AiProtocol protocol,
                             const std::atomic_bool *cancel, DeepSeekClientResult *result)
{
    constexpr size_t ERROR_LIMIT = 4096;
    result->error = "TokenHub authentication rejected (HTTP 401)";
    esp_http_client_set_timeout_ms(client, 2000);
    std::string json;
    char buffer[512];
    while ((!cancel || !*cancel) && json.size() < ERROR_LIMIT) {
        const int count = esp_http_client_read(client, buffer,
                                               std::min(sizeof(buffer), ERROR_LIMIT - json.size()));
        if (count <= 0) break;
        json.append(buffer, count);
        if (esp_http_client_is_complete_data_received(client)) break;
    }
    if (cancel && *cancel) {
        result->canceled = true;
        result->error = "Canceled";
        return;
    }

    std::string_view error;
    if (!app_json::member(json, "error", &error)) return;
    const char *known_code = "-";
    std::string code;
    if (protocol == AiProtocol::Messages) {
        if (json_member_string(error, "type", &code) && code == "authentication_error") {
            known_code = "authentication_error";
        }
    } else if (json_member_string(error, "code", &code)) {
        if (code == "401001") {
            known_code = "401001";
            result->error = "TokenHub did not recognize the credentials (401001)";
        } else if (code == "401002") {
            known_code = "401002";
            result->error = "TokenHub API Key is invalid or for another region (401002)";
        } else if (code == "401003") {
            known_code = "401003";
            result->error = "TokenHub API Key has expired (401003)";
        } else if (code == "401004") {
            known_code = "401004";
            result->error = "TokenHub API Key is disabled (401004)";
        } else if (code == "401005") {
            known_code = "401005";
            result->error = "TokenHub signature verification failed (401005)";
        }
    }
    std::string request_id;
    json_member_string(error, protocol == AiProtocol::Messages ? "reqid" : "request_id",
                       &request_id);
    ESP_LOGW(TAG, "TokenHub authentication rejected: HTTP 401 code=%s request_id=%s",
             known_code, tencent_request_id(request_id) ? request_id.c_str() : "-");
}

void read_cloud_reply(esp_http_client_handle_t client, const AiModelConfig &model,
                      const std::atomic_bool *cancel, DeepSeekClientResult *result)
{
    constexpr size_t MAX_REPLY_BYTES = 256 * 1024;
    if (result->http_status == 401 && model.provider == AiProvider::Tencent) {
        read_tencent_auth_error(client, model.protocol, cancel, result);
        return;
    }
    if (result->http_status < 200 || result->http_status >= 300) {
        result->error = "HTTP " + std::to_string(result->http_status);
        return;
    }
    std::string json;
    char buffer[2048];
    while (!cancel || !*cancel) {
        const int count = esp_http_client_read(client, buffer, sizeof(buffer));
        if (count <= 0) break;
        if (json.size() + count > MAX_REPLY_BYTES) {
            result->error = "Model response exceeds device limit";
            return;
        }
        json.append(buffer, count);
    }
    if (cancel && *cancel) {
        result->canceled = true;
        result->error = "Canceled";
    } else if (!esp_http_client_is_complete_data_received(client)) {
        result->error = "Model response was interrupted";
    } else {
        decode_cloud_reply(model.protocol, json, result);
        if (result->error.empty()) {
            result->empty_text = result->content.find_first_not_of(" \t\r\n") == std::string::npos;
            result->success = !result->empty_text;
            if (result->empty_text) result->error = "Model returned no text";
        }
    }
}

int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parse_hex4(const std::string &text, size_t pos, uint32_t *value)
{
    if (pos + 4 > text.size()) return false;
    uint32_t result = 0;
    for (size_t i = 0; i < 4; ++i) {
        int digit = hex_value(text[pos + i]);
        if (digit < 0) return false;
        result = (result << 4) | static_cast<uint32_t>(digit);
    }
    *value = result;
    return true;
}

void append_utf8(std::string *out, uint32_t cp)
{
    if (cp <= 0x7f) out->push_back(static_cast<char>(cp));
    else if (cp <= 0x7ff) {
        out->push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        out->push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else {
        out->push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

bool json_string_value(const std::string &json, const char *key, std::string *value)
{
    std::string marker = std::string("\"") + key + "\":";
    size_t pos = json.find(marker);
    if (pos == std::string::npos) return false;
    pos += marker.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string out;
    for (; pos < json.size(); ++pos) {
        char c = json[pos];
        if (c == '"') {
            *value = std::move(out);
            return true;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (++pos >= json.size()) return false;
        c = json[pos];
        if (c == 'n') out.push_back('\n');
        else if (c == 'r') out.push_back('\r');
        else if (c == 't') out.push_back('\t');
        else if (c == 'b') out.push_back('\b');
        else if (c == 'f') out.push_back('\f');
        else if (c == '"' || c == '\\' || c == '/') out.push_back(c);
        else if (c == 'u') {
            uint32_t cp = 0;
            if (!parse_hex4(json, pos + 1, &cp)) return false;
            pos += 4;
            if (cp >= 0xd800 && cp <= 0xdbff && pos + 6 < json.size() &&
                json[pos + 1] == '\\' && json[pos + 2] == 'u') {
                uint32_t low = 0;
                if (parse_hex4(json, pos + 3, &low) && low >= 0xdc00 && low <= 0xdfff) {
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                    pos += 6;
                }
            }
            append_utf8(&out, cp);
        }
    }
    return false;
}

bool consume_sse_line(const std::string &line, DeepSeekClientResult *result)
{
    if (line.rfind("data:", 0) != 0) return false;
    size_t pos = 5;
    while (pos < line.size() && line[pos] == ' ') ++pos;
    if (line.compare(pos, 6, "[DONE]") == 0) return true;
    const auto json = line.substr(pos);
    std::string reason;
    if (json_string_value(json, "finish_reason", &reason)) {
        if (reason == "length") result->truncated = true;
        if (reason == "content_filter" || reason == "tool_calls") {
            result->error = "Model response was interrupted";
        }
    }
    std::string delta;
    if (json_string_value(json, "content", &delta)) {
        if (result->content.size() + delta.size() <= MAX_RESPONSE_BYTES) {
            result->content.append(delta);
        } else {
            result->truncated = true;
        }
    }
    return false;
}

size_t utf8_codepoint_count(const std::string &text)
{
    size_t count = 0;
    for (size_t pos = 0; pos < text.size(); ++count) {
        const unsigned char c = static_cast<unsigned char>(text[pos]);
        size_t bytes = (c & 0x80) == 0 ? 1
                     : (c & 0xe0) == 0xc0 ? 2
                     : (c & 0xf0) == 0xe0 ? 3
                     : (c & 0xf8) == 0xf0 ? 4 : 1;
        pos += std::min(bytes, text.size() - pos);
    }
    return count;
}

std::string take_utf8_prefix(std::string *text, size_t codepoints)
{
    size_t pos = 0;
    for (size_t count = 0; pos < text->size() && count < codepoints; ++count) {
        const unsigned char c = static_cast<unsigned char>((*text)[pos]);
        size_t bytes = (c & 0x80) == 0 ? 1
                     : (c & 0xe0) == 0xc0 ? 2
                     : (c & 0xf0) == 0xe0 ? 3
                     : (c & 0xf8) == 0xf0 ? 4 : 1;
        pos += std::min(bytes, text->size() - pos);
    }
    std::string prefix = text->substr(0, pos);
    text->erase(0, pos);
    return prefix;
}

}  // namespace

DeepSeekClientResult DeepSeekClient::validate(const DeepSeekConfig &config, AiProvider provider)
{
    DeepSeekClientResult result;
    const bool tencent = provider == AiProvider::Tencent;
    if (!tencent && provider != AiProvider::DeepSeek) return result;
    const auto &settings = ai_provider_config(config, provider);
    if (settings.api_key.empty()) {
        result.error = tencent ? "API Key is not configured" : "DeepSeek API key is not configured";
        return result;
    }
    esp_err_t wifi_err = wifi_setting_connect_saved(CONFIG_WIFI_SETTING_CONNECT_TIMEOUT_MS);
    WifiShutdownGuard wifi_guard;
    if (wifi_err != ESP_OK) {
        result.error = std::string("WiFi connection failed: ") + esp_err_to_name(wifi_err);
        return result;
    }

    wifi::RequestPowerGuard power_guard(TAG, wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_WIFI);
    ConnectionTrace trace;
    trace.operation = tencent ? "TokenHub models" : "models";
    const std::string url = settings.base_url + "/models";
    auto client = open_connection(settings.api_key, AiProtocol::Chat, false, url.c_str(),
                                  HTTP_METHOD_GET, 0, nullptr, &trace, &result);
    if (!client) return result;
    if (esp_http_client_fetch_headers(client) < 0) {
        log_transport_failure(client, ESP_FAIL, trace, "response-headers");
        result.error = tencent ? "Model response was interrupted" : "DeepSeek response was interrupted";
        esp_http_client_cleanup(client);
        return result;
    }
    result.http_status = esp_http_client_get_status_code(client);
    if (tencent) {
        ESP_LOGI(TAG, "TokenHub Guangzhou GET /v1/models: HTTP %d", result.http_status);
        if (result.http_status == 200) {
            result.success = true;
            result.content = "TokenHub Guangzhou API Key verified";
        } else if (result.http_status == 401) {
            read_tencent_auth_error(client, AiProtocol::Chat, nullptr, &result);
        } else {
            result.error = "HTTP " + std::to_string(result.http_status);
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return result;
    }
    char buffer[1024];
    std::string body;
    while (body.size() < 16 * 1024) {
        int count = esp_http_client_read(client, buffer, sizeof(buffer));
        if (count <= 0) break;
        body.append(buffer, std::min<size_t>(count, 16 * 1024 - body.size()));
    }
    const bool complete = esp_http_client_is_complete_data_received(client);
    if (!complete) log_transport_failure(client, ESP_FAIL, trace, "models-body");
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (!complete) {
        result.error = "DeepSeek response was interrupted";
        return result;
    }
    if (result.http_status < 200 || result.http_status >= 300) {
        std::string api_error;
        result.error = json_string_value(body, "message", &api_error)
                           ? api_error
                           : "DeepSeek HTTP error " + std::to_string(result.http_status);
        return result;
    }
    // /models lists the current ID, not necessarily the legacy aliases that
    // chat requests still accept. Match quoted IDs to avoid prefix matches.
    const bool flash = body.find("\"deepseek-flash\"") != std::string::npos ||
                       body.find("\"deepseek-v4-flash\"") != std::string::npos;
    const bool pro = body.find("\"deepseek-v4-pro\"") != std::string::npos;
    ESP_LOGI(TAG, "model discovery: flash=%d pro=%d bytes=%u", flash, pro,
             static_cast<unsigned>(body.size()));
    if (!flash || !pro) {
        result.error = "API key is valid, but Flash or Pro is unavailable";
        return result;
    }
    result.success = true;
    result.content = "API key valid: Flash and Pro available";
    return result;
}

DeepSeekClientResult DeepSeekClient::transcribe(const DeepSeekConfig &config,
                                                const int16_t *pcm, size_t sample_count,
                                                unsigned sample_rate,
                                                const std::atomic_bool *cancel)
{
    DeepSeekClientResult result;
    const auto *model = ai_selected_speech_model(config);
    const auto &provider = ai_provider_config(config, AiProvider::Alibaba);
    if (!model || provider.api_key.empty() || !pcm || !sample_count ||
        sample_count > MAX_REQUEST_BYTES / 4 || !sample_rate) {
        result.error = "Speech transcription request is invalid";
        return result;
    }

    wifi::RequestPowerGuard wifi_guard(TAG, wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_WIFI);
    const auto path = provider.base_url.find('/', sizeof("https://") - 1);
    const auto url = provider.base_url.substr(0, path) +
        "/api/v1/services/aigc/multimodal-generation/generation";
    const std::string prefix = std::string("{\"model\":\"") + json_escape(model->id) +
        "\",\"input\":{\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"input_audio\","
        "\"input_audio\":{\"data\":\"data:audio/wav;base64,";
    const std::string suffix = "\"}}]}]},\"parameters\":{\"format\":\"wav\",\"sample_rate\":\"" +
        std::to_string(sample_rate) + "\"}}";
    const size_t wav_bytes = 44 + sample_count * sizeof(*pcm);
    const size_t body_bytes = prefix.size() + ((wav_bytes + 2) / 3) * 4 + suffix.size();
    ConnectionTrace trace;
    trace.operation = "speech transcription";
    auto client = open_connection(provider.api_key, model->protocol, false, url.c_str(),
                                  HTTP_METHOD_POST, body_bytes, cancel, &trace, &result);
    if (!client) return result;
    const std::unique_ptr<std::remove_pointer_t<esp_http_client_handle_t>,
                          decltype(&esp_http_client_cleanup)> cleanup(client, esp_http_client_cleanup);
    const auto canceled = [&] {
        if (!cancel || !cancel->load()) return false;
        result.canceled = true;
        result.error = "Canceled";
        return true;
    };
    const auto write = [&](const char *data, size_t bytes) {
        while (bytes) {
            if (canceled()) return false;
            const int written = esp_http_client_write(client, data, bytes);
            if (written <= 0) {
                log_transport_failure(client, ESP_FAIL, trace, "request-body");
                result.error = "Speech transcription upload failed";
                return false;
            }
            data += written;
            bytes -= written;
        }
        return true;
    };
    if (!write(prefix.data(), prefix.size()) || !upload_wav_base64(pcm, sample_count, sample_rate, write) ||
        !write(suffix.data(), suffix.size()) || canceled()) return result;

    if (esp_http_client_fetch_headers(client) < 0) {
        log_transport_failure(client, ESP_FAIL, trace, "response-headers");
        result.error = "Speech transcription response was interrupted";
        return result;
    }
    result.http_status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "speech transcription status=%d model=%s bytes=%u",
             result.http_status, model->id.c_str(), unsigned(body_bytes));
    if (result.http_status < 200 || result.http_status >= 300) {
        result.error = "HTTP " + std::to_string(result.http_status);
        return result;
    }
    std::string json;
    char buffer[2048];
    while (!canceled()) {
        const int count = esp_http_client_read(client, buffer, sizeof(buffer));
        if (count <= 0) break;
        if (json.size() + count > MAX_RESPONSE_BYTES) {
            result.error = "Model response exceeds device limit";
            return result;
        }
        json.append(buffer, count);
    }
    if (canceled()) return result;
    if (!esp_http_client_is_complete_data_received(client)) {
        result.error = "Speech transcription response was interrupted";
        return result;
    }

    std::string_view output;
    if (!app_json::member(json, "output", &output) ||
        !json_member_string(output, "text", &result.content)) {
        std::string code;
        if (json_member_string(json, "code", &code) &&
            !code.empty() && code.size() <= 64 &&
            code.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
                std::string::npos) {
            result.error = "Speech transcription failed: " + code;
            return result;
        }
        result.content.clear();
    }
    const size_t first = result.content.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        result.empty_text = true;
        result.error = "No speech recognized";
        return result;
    }
    result.content.erase(result.content.find_last_not_of(" \t\r\n") + 1);
    result.content.erase(0, first);
    result.success = true;
    return result;
}

DeepSeekClientResult DeepSeekClient::chat(const DeepSeekConfig &config,
                                          DeepSeekModel model,
                                          bool thinking,
                                          const std::vector<DeepSeekMessage> &messages,
                                          const std::atomic_bool *cancel_requested,
                                          DeepSeekStreamCallback stream_callback,
                                          void *stream_context,
                                          const std::string &instructions,
                                          unsigned max_output_tokens)
{
    DeepSeekClientResult result;
    const auto *entry = ai_find_model(config, model);
    if (!entry || !ai_text_chat_available(config, *entry)) {
        result.error = "Configure this text model and its provider first";
        return result;
    }
    if (messages.empty()) {
        result.error = "Conversation is empty";
        return result;
    }

    // This function runs on a PSRAM-backed task stack. NVS/flash access can
    // disable the external-memory cache, so the Activity prepares the selected
    // network from its internal stack before creating this worker.
    if (!wifi_setting_is_connected()) {
        result.error = "Network was not prepared before starting the chat task";
        return result;
    }
    if (cancel_requested && *cancel_requested) {
        result.canceled = true;
        result.error = "Canceled";
        return result;
    }

    ChatRequest request;
    if (!plan_chat_request(*entry, thinking, messages, instructions, max_output_tokens,
                           &request, &result.error)) return result;
    wifi::RequestPowerGuard power_guard(TAG, wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_WIFI);
    const auto &provider = ai_provider_config(config, entry->provider);
    const bool streaming = entry->provider == AiProvider::DeepSeek;
    const auto url = chat_url(provider, *entry);
    ConnectionTrace trace;
    trace.operation = "chat";
    auto client = open_connection(provider.api_key, entry->protocol, streaming, url.c_str(),
                                  HTTP_METHOD_POST, request.body_bytes,
                                  cancel_requested, &trace, &result);
    if (!client) return result;
    if (!send_chat_request(client, request, entry->protocol, cancel_requested, trace, &result)) {
        esp_http_client_cleanup(client);
        return result;
    }
    ESP_LOGI(TAG, "chat body sent: bytes=%u time=%lld ms; awaiting response",
             unsigned(request.body_bytes), static_cast<long long>((esp_timer_get_time()-trace.begin_us)/1000));
    if (esp_http_client_fetch_headers(client) < 0) {
        log_transport_failure(client, ESP_FAIL, trace, "response-headers");
        result.error = "DeepSeek response was interrupted";
        esp_http_client_cleanup(client);
        return result;
    }
    result.http_status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "response status=%d model=%s", result.http_status,
             entry->id.c_str());
    if (!streaming) {
        read_cloud_reply(client, *entry, cancel_requested, &result);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return result;
    }

    char buffer[2048];
    std::string pending;
    std::string stream_batch;
    std::string error_body;
    bool stream_done = false;
    bool stream_delivery_failed = false;
    while (!stream_done && !stream_delivery_failed &&
           !(cancel_requested && *cancel_requested)) {
        int count = esp_http_client_read(client, buffer, sizeof(buffer));
        if (count <= 0) {
            if (count < 0 || !esp_http_client_is_complete_data_received(client))
                log_transport_failure(client, ESP_FAIL, trace, "stream-read");
            break;
        }
        if (result.http_status >= 200 && result.http_status < 300) {
            pending.append(buffer, count);
            size_t newline = 0;
            while ((newline = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, newline);
                pending.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                const size_t content_before = result.content.size();
                stream_done = consume_sse_line(line, &result) || stream_done;
                if (result.content.size() > content_before) {
                    stream_batch.append(result.content, content_before,
                                        result.content.size() - content_before);
                    while (stream_callback && utf8_codepoint_count(stream_batch) >= 30) {
                        std::string chunk = take_utf8_prefix(&stream_batch, 30);
                        if (!stream_callback(stream_context, chunk)) {
                            stream_delivery_failed = true;
                            break;
                        }
                    }
                }
                if (stream_delivery_failed) break;
            }
        } else if (error_body.size() < 8192) {
            error_body.append(buffer, std::min<size_t>(count, 8192 - error_body.size()));
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (!stream_delivery_failed && stream_callback && !stream_batch.empty()) {
        stream_delivery_failed = !stream_callback(stream_context, stream_batch);
    }

    if (cancel_requested && *cancel_requested) {
        result.canceled = true;
        result.error = "Canceled";
        return result;
    }
    if (stream_delivery_failed) {
        result.error = "DeepSeek stream display was interrupted";
        return result;
    }
    if (result.http_status < 200 || result.http_status >= 300) {
        std::string api_error;
        result.error = json_string_value(error_body, "message", &api_error)
                           ? api_error
                           : "DeepSeek HTTP error " + std::to_string(result.http_status);
        return result;
    }
    if (!stream_done) {
        result.error = "DeepSeek response was interrupted";
        return result;
    }
    if (!result.error.empty()) return result;
    result.empty_text = result.content.find_first_not_of(" \t\r\n") == std::string::npos;
    if (result.empty_text) {
        result.error = "DeepSeek returned an empty response";
        return result;
    }
    result.success = true;
    return result;
}
