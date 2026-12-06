#include "wifi/PublicIpv4Dns.h"

#include "utils/Json.h"

#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <lwip/inet.h>
#include <algorithm>
#include <cstring>

namespace wifi {
namespace {

constexpr size_t MAX_DNS_ADDRESSES = 2;
constexpr char DNS_HOST[] = "dns.alidns.com";
constexpr char DNS_URL[] = "https://223.5.5.5/resolve?name=";

bool cancelled(const std::atomic_bool *cancel)
{
    return cancel && cancel->load(std::memory_order_relaxed);
}

struct DnsResponse {
    char data[2048];
    size_t size = 0;
    const std::atomic<bool> *cancel;
    bool overflow = false;
};

esp_err_t collect_dns_response(esp_http_client_event_t *event)
{
    auto &response = *static_cast<DnsResponse *>(event->user_data);
    if (cancelled(response.cancel)) return ESP_FAIL;
    if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0) return ESP_OK;
    const size_t size = static_cast<size_t>(event->data_len);
    if (size > sizeof(response.data) - response.size) {
        response.overflow = true;
        return ESP_FAIL;
    }
    std::memcpy(response.data + response.size, event->data, size);
    response.size += size;
    return ESP_OK;
}

std::vector<std::string> parse_ipv4_answers(std::string_view body, std::string_view excluded)
{
    namespace json = app_json;
    std::string_view value, answers, entry;
    int64_t number = 0;
    bool truncated = false;
    if (!json::member(body, "Status", &value) || !json::integer(value, &number) || number != 0 ||
        (json::member(body, "TC", &value) && (!json::boolean(value, &truncated) || truncated)) ||
        !json::member(body, "Answer", &answers)) return {};
    std::vector<std::string> addresses;
    json::ObjectIterator records(answers);
    while (addresses.size() < MAX_DNS_ADDRESSES && records.next(&entry)) {
        if (!json::member(entry, "type", &value) || !json::integer(value, &number) || number != 1) continue;
        std::string address;
        in_addr ip{};
        if (json::member(entry, "data", &value) && json::string(value, &address) &&
            address.find('\0') == std::string::npos &&
            inet_pton(AF_INET, address.c_str(), &ip) == 1 && ip.s_addr != 0 &&
            address != excluded &&
            std::find(addresses.begin(), addresses.end(), address) == addresses.end()) {
            addresses.push_back(std::move(address));
        }
    }
    return addresses;
}

} // namespace

PublicDnsResult resolve_public_ipv4(std::string_view hostname, std::string_view excluded,
                                    const std::atomic_bool *cancel, struct ifreq *interface_name)
{
    PublicDnsResult result;
    if (cancelled(cancel) || hostname.empty() || hostname.size() > 253 ||
        hostname.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") !=
            std::string_view::npos) return result;

    const auto url = DNS_URL + std::string(hostname) + "&type=A";
    DnsResponse response{};
    response.cancel = cancel;
    esp_http_client_config_t cfg{};
    cfg.url = url.c_str();
    cfg.common_name = DNS_HOST;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.addr_type = HTTP_ADDR_TYPE_INET;
    cfg.disable_auto_redirect = true;
    cfg.timeout_ms = 4000;
    cfg.event_handler = collect_dns_response;
    cfg.user_data = &response;
    cfg.if_name = interface_name;
    auto client = esp_http_client_init(&cfg);
    if (!client) return result;
    result.error = esp_http_client_set_header(client, "Host", DNS_HOST);
    if (result.error == ESP_OK) result.error = esp_http_client_perform(client);
    result.http_status = esp_http_client_get_status_code(client);
    const bool complete = esp_http_client_is_complete_data_received(client);
    esp_http_client_cleanup(client);

    if (result.error == ESP_OK && result.http_status == 200 && complete &&
        !response.overflow && !cancelled(cancel)) {
        result.addresses = parse_ipv4_answers({response.data, response.size}, excluded);
    }
    return result;
}

} // namespace wifi
