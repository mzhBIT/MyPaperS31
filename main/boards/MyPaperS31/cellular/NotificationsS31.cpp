#include "NotificationsS31.h"

#include <algorithm>
#include <atomic>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>

namespace mypaper::board::s31::notifications {
namespace {
constexpr const char *tag = "S31_NOTICES";
constexpr const char *nvs_namespace = "phone";
constexpr const char *nvs_key = "pending_notices";
constexpr const char *sms_key = "sms_flags_v1";
constexpr uint64_t unread_bit = uint64_t{1} << 63;
std::vector<uint64_t> sms_flags;
bool flags_dirty = false;

uint64_t identity(const ml307_sms_message_t &message)
{
    uint64_t hash = 14695981039346656037ULL;
    for (const char *field : {message.address, message.timestamp, message.text}) {
        do {
            hash = (hash ^ static_cast<uint8_t>(*field)) * 1099511628211ULL;
        } while (*field++);
    }
    return hash & ~unread_bit;
}

auto find_sms(uint64_t id)
{
    return std::find_if(sms_flags.begin(), sms_flags.end(),
                        [id](uint64_t item) { return (item & ~unread_bit) == id; });
}
constexpr uint32_t count_mask = UINT16_MAX;
constexpr unsigned call_shift = 16;
std::atomic<uint32_t> counters{0};
uint32_t saved = 0;
int64_t retry_at = 0;

void add(unsigned count, unsigned shift)
{
    auto previous = counters.load(std::memory_order_relaxed);
    for (;;) {
        const auto old_count = (previous >> shift) & count_mask;
        const auto new_count = old_count + std::min<uint32_t>(count, count_mask - old_count);
        const auto updated = (previous & ~(count_mask << shift)) | (new_count << shift);
        if (counters.compare_exchange_weak(previous, updated, std::memory_order_relaxed)) return;
    }
}
}

void init()
{
    nvs_handle_t handle;
    if (nvs_open(nvs_namespace, NVS_READONLY, &handle) != ESP_OK) return;
    uint32_t stored = 0;
    if (nvs_get_u32(handle, nvs_key, &stored) == ESP_OK) {
        saved = stored;
        counters.store(stored, std::memory_order_relaxed);
    }
    size_t bytes = 0;
    if (nvs_get_blob(handle, sms_key, nullptr, &bytes) == ESP_OK && bytes &&
        bytes % sizeof(uint64_t) == 0 && bytes <= 4 * ML307_SMS_MAX_MESSAGES * sizeof(uint64_t)) {
        sms_flags.resize(bytes / sizeof(uint64_t));
        if (nvs_get_blob(handle, sms_key, sms_flags.data(), &bytes) != ESP_OK) sms_flags.clear();
    }
    nvs_close(handle);
}

void save_pending()
{
    const auto value = counters.load(std::memory_order_relaxed);
    if ((value == saved && !flags_dirty) || esp_timer_get_time() < retry_at) return;
    nvs_handle_t handle;
    auto result = nvs_open(nvs_namespace, NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = nvs_set_u32(handle, nvs_key, value);
        if (result == ESP_OK && flags_dirty) {
            if (sms_flags.empty()) {
                result = nvs_erase_key(handle, sms_key);
                if (result == ESP_ERR_NVS_NOT_FOUND) result = ESP_OK;
            } else {
                result = nvs_set_blob(handle, sms_key, sms_flags.data(), sms_flags.size() * sizeof(uint64_t));
            }
        }
        if (result == ESP_OK) result = nvs_commit(handle);
        nvs_close(handle);
    }
    if (result == ESP_OK) {
        saved = value;
        flags_dirty = false;
    }
    else {
        retry_at = esp_timer_get_time() + 5000000;
        ESP_LOGW(tag, "saving notification counts: %s", esp_err_to_name(result));
    }
}

Counts counts()
{
    const auto value = counters.load(std::memory_order_relaxed);
    return {uint16_t(value), uint16_t(value >> call_shift)};
}

void add_sms(unsigned count) { add(count, 0); }
void add_missed_call() { add(1, call_shift); }
void restore_sms_flags(std::vector<ml307_sms_message_t> &messages, bool fresh)
{
    const unsigned pending = counts().unread_sms;
    unsigned unread = 0;
    std::vector<uint64_t> next;
    next.reserve(messages.size());
    for (auto &message : messages) {
        if (message.outgoing) { message.unread = false; continue; }
        const auto found = find_sms(identity(message));
        if (found != sms_flags.end()) message.unread = (*found & unread_bit) != 0;
        else if (!fresh || message.archive_id) message.unread = false;
        if (message.unread) ++unread;
    }
    if (!fresh) return;
    for (auto iter = messages.rbegin(); iter != messages.rend(); ++iter) {
        if (iter->outgoing) continue;
        const auto id = identity(*iter);
        if (!iter->unread && unread < pending && find_sms(id) == sms_flags.end()) {
            iter->unread = true;
            ++unread;
        }
        next.push_back(id | (iter->unread ? unread_bit : 0));
    }
    if (next != sms_flags) {
        sms_flags.swap(next);
        flags_dirty = true;
    }
    if (unread > pending) add_sms(unread - pending);
}

void read_sms(const std::vector<ml307_sms_message_t> &messages, const std::vector<size_t> &indices)
{
    unsigned consumed = 0;
    for (size_t index : indices) {
        const auto &message = messages[index];
        if (!message.unread || message.outgoing) continue;
        const auto found = find_sms(identity(message));
        if (found == sms_flags.end() || !(*found & unread_bit)) continue;
        *found &= ~unread_bit;
        ++consumed;
    }
    if (!consumed) return;
    flags_dirty = true;
    auto previous = counters.load(std::memory_order_relaxed);
    while (!counters.compare_exchange_weak(previous, previous - std::min<uint32_t>(previous & count_mask, consumed),
                                            std::memory_order_relaxed)) {}
    save_pending();
}
void clear_missed_calls() { counters.fetch_and(count_mask, std::memory_order_relaxed); }
}
