#include "SmsS31.h"

#include "PhoneCallS31.h"
#include "NotificationsS31.h"
#include "SmsArchiveS31.h"
#include "audio/phone_ringtone.h"
#include "boards/MyPaperS31/VibrationS31.h"
#include "uart_eth_modem.h"
#include "modem/SmsPdu.h"
#include "time/time_basis.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

namespace {
enum class Operation { List, Read, Send, Remove, Clock };

struct Request {
    Operation op;
    int index = -1;
    ml307_sms_message_t *messages = nullptr;
    size_t capacity = 0;
    size_t *count = nullptr;
    const char *address = nullptr;
    const char *text = nullptr;
    int64_t sort_key = 0;
    int64_t *utc = nullptr;
    esp_err_t result = ESP_ERR_INVALID_STATE;
    bool taken = false;
    bool done = false;
};

std::mutex request_mutex;
std::condition_variable request_changed;
Request *pending = nullptr;
std::atomic<bool> ready{false}, new_message{false};
std::atomic<uint32_t> receive_revision{0}, alerted_revision{0};
std::atomic<bool> mailbox_check_requested{false}, mailbox_check_running{false};

struct SmsStore {
    char name[16]{};
    unsigned used = 0;
    unsigned slots = 0;
    bool operator==(const SmsStore&) const = default;
};

struct MailboxStatus {
    SmsStore read, write, receive;
    bool operator==(const MailboxStatus&) const = default;
};

MailboxStatus last_mailbox;
uint32_t last_mailbox_revision = 0;
bool mailbox_known = false;

void notify_new_sms(unsigned count)
{
    mypaper::board::s31::notifications::add_sms(count);
    receive_revision.fetch_add(count);
    new_message.store(true);
}

// The cellular worker retains ownership until the caller receives the result.
// If the worker has yet to take a timed-out request, cancel it before returning.
esp_err_t submit(Request &job)
{
    std::unique_lock<std::mutex> lock(request_mutex);
    if (!ready.load() || pending) return ESP_ERR_INVALID_STATE;
    pending = &job;
    if (!request_changed.wait_for(lock, std::chrono::seconds(7), [&] { return job.taken; })) {
        pending = nullptr;
        ESP_LOGW("S31_SMS", "AT worker pickup timeout: operation=%d", int(job.op));
        return ESP_ERR_TIMEOUT;
    }
    request_changed.wait(lock, [&] { return job.done; });
    return job.result;
}

esp_err_t send(UartEthModem &modem, const std::string &command, std::string &response,
               uint32_t timeout_ms = 3000)
{
    return modem.SendAtCollectUntil(command, response, timeout_ms, "OK");
}

esp_err_t read_mailbox_status(UartEthModem &modem, MailboxStatus &status)
{
    std::string response;
    const auto result = send(modem, "AT+CPMS?", response, 1500);
    if (result != ESP_OK) return result;
    const auto label = response.find("+CPMS:");
    if (label == std::string::npos) return ESP_ERR_INVALID_RESPONSE;
    const int fields = std::sscanf(response.c_str() + label,
        "+CPMS: \"%15[^\"]\" , %u , %u , \"%15[^\"]\" , %u , %u , \"%15[^\"]\" , %u , %u",
        status.read.name, &status.read.used, &status.read.slots,
        status.write.name, &status.write.used, &status.write.slots,
        status.receive.name, &status.receive.used, &status.receive.slots);
    if (fields < 3 || status.read.used > status.read.slots) return ESP_ERR_INVALID_RESPONSE;
    if (fields < 6 || status.write.used > status.write.slots) status.write = SmsStore{};
    if (fields < 9 || status.receive.used > status.receive.slots) status.receive = SmsStore{};
    return ESP_OK;
}

void log_mailbox_status(const MailboxStatus &status)
{
    const int receive_full = !status.receive.name[0] ? -1 : int(status.receive.used == status.receive.slots);
    ESP_LOG_LEVEL(receive_full == 1 ? ESP_LOG_WARN : ESP_LOG_INFO, "S31_SMS",
        "mailbox: read=%s %u/%u write=%s %u/%u receive=%s %u/%u receive_full=%d",
        status.read.name, status.read.used, status.read.slots,
        status.write.name[0] ? status.write.name : "unknown", status.write.used, status.write.slots,
        status.receive.name[0] ? status.receive.name : "unknown", status.receive.used, status.receive.slots,
        receive_full);
}

void remember_mailbox(const MailboxStatus &status)
{
    last_mailbox = status;
    last_mailbox_revision = receive_revision.load();
    mailbox_known = true;
}

void reclaim_inbox_space(UartEthModem &modem, MailboxStatus &status);

void check_mailbox(UartEthModem &modem)
{
    MailboxStatus status;
    const auto result = read_mailbox_status(modem, status);
    if (result != ESP_OK) {
        ESP_LOGW("S31_SMS", "background mailbox check failed: %s", esp_err_to_name(result));
        return;
    }
    if (!mailbox_known || status != last_mailbox) log_mailbox_status(status);
    if (mailbox_known && status.read.used > last_mailbox.read.used &&
        std::strcmp(status.read.name, last_mailbox.read.name) == 0 &&
        last_mailbox_revision == receive_revision.load()) {
        notify_new_sms(status.read.used - last_mailbox.read.used);
        ESP_LOGI("S31_SMS", "new SMS detected by mailbox check: used=%u", status.read.used);
    }
    reclaim_inbox_space(modem, status);
    remember_mailbox(status);
}

std::string_view readback_pdu(std::string_view response)
{
    const auto header = response.find("+CMGR:");
    if (header == std::string_view::npos) return {};
    const auto header_end = response.find_first_of("\r\n", header);
    if (header_end == std::string_view::npos) return {};
    const auto start = response.find_first_not_of("\r\n", header_end);
    if (start == std::string_view::npos) return {};
    const auto end = response.find_first_of("\r\n", start);
    const auto pdu = response.substr(start, end - start);
    if (pdu.empty() || pdu.size() % 2 ||
        pdu.find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos) return {};
    return pdu;
}

bool decode_read(const std::string &response, int index, ml307_sms_message_t &message)
{
    size_t count = 0;
    sms_pdu::parse_list(response, &message, 1, &count, "+CMGR:");
    if (!count) return false;
    message.index = index;
    if (!message.sort_key) message.sort_key = index;
    return true;
}

template <typename Visitor>
esp_err_t visit_mailbox(UartEthModem &modem, const MailboxStatus &status, unsigned &seen, Visitor visit)
{
    using namespace mypaper::board::s31;
    constexpr unsigned max_slots = 256;
    const unsigned used = status.read.used, slots = status.read.slots;
    if (slots > max_slots) return ESP_ERR_INVALID_RESPONSE;
    std::string response;
    const auto deadline = esp_timer_get_time() + 6000000;
    for (unsigned index = 0; index <= slots && seen < used; ++index) {
        if (phone::busy() || phone::incoming_check_pending()) return ESP_ERR_INVALID_STATE;
        const auto remaining_ms = (deadline - esp_timer_get_time()) / 1000;
        if (remaining_ms < 100) return ESP_ERR_TIMEOUT;
        const auto err = send(modem, "AT+CMGR=" + std::to_string(index), response,
                              std::min<int64_t>(500, remaining_ms));
        if (err != ESP_OK && err != ESP_FAIL) return err;
        if (err == ESP_FAIL) {
            const auto reply = sms::parse_send_reply(response);
            if (reply.cms_error >= 0 && reply.cms_error != 321) return err;
            if (response.find("+CME ERROR:") != std::string::npos) return err;
            continue;
        }
        if (response.find("+CMGR:") == std::string::npos) continue;
        ++seen;

        visit(index, response);
    }
    return seen == used ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t list_by_index(UartEthModem &modem, Request &job)
{
    if (mypaper::board::s31::phone::incoming_check_pending()) return ESP_ERR_INVALID_STATE;
    const auto started = esp_timer_get_time();
    MailboxStatus status;
    const auto storage = read_mailbox_status(modem, status);
    if (storage != ESP_OK) return storage;
    log_mailbox_status(status);
    unsigned seen = 0;
    size_t count = 0;
    const auto listed = visit_mailbox(modem, status, seen, [&](int index, const std::string &response) {
        ml307_sms_message_t message{};
        if (!decode_read(response, index, message)) return;
        if (count < job.capacity) {
            job.messages[count++] = message;
        } else {
            const auto oldest = std::min_element(job.messages, job.messages + count,
                [](const auto &a, const auto &b) { return a.sort_key < b.sort_key; });
            if (message.sort_key >= oldest->sort_key) *oldest = message;
        }
    });
    if (listed != ESP_OK) return listed;
    ESP_LOGI("S31_SMS", "index list: used=%u slots=%u read=%u shown=%zu time=%ld ms",
             status.read.used, status.read.slots, seen, count, long((esp_timer_get_time() - started) / 1000));
    remember_mailbox(status);
    *job.count = count;
    return ESP_OK;
}

esp_err_t remove_slot(UartEthModem &modem, int index, std::string_view expected,
                      MailboxStatus &status, const Request *selected = nullptr)
{
    using namespace mypaper::board::s31;
    const std::string read_command = "AT+CMGR=" + std::to_string(index);
    std::string previous, response;
    const auto first = send(modem, read_command, previous, 700);
    if (first != ESP_OK) return first;
    const auto pdu = readback_pdu(previous);
    if (pdu.empty() || (!expected.empty() && pdu != expected)) return ESP_ERR_INVALID_RESPONSE;
    if (selected && selected->address && selected->text) {
        ml307_sms_message_t current{};
        if (!decode_read(previous, index, current) || current.sort_key != selected->sort_key ||
            std::strcmp(current.address, selected->address) != 0 ||
            std::strcmp(current.text, selected->text) != 0) return ESP_ERR_NOT_FOUND;
    }
    if (phone::busy() || phone::incoming_check_pending()) return ESP_ERR_INVALID_STATE;
    const auto removed = send(modem, "AT+CMGD=" + std::to_string(index), response);
    if (removed != ESP_OK) {
        ESP_LOGW("S31_SMS", "delete index=%d command=%s", index, esp_err_to_name(removed));
        return removed;
    }

    const auto verified = send(modem, read_command, response, 700);
    const auto current = readback_pdu(response);
    const bool missing = (verified == ESP_OK && response.find("+CMGR:") == std::string::npos) ||
        (verified == ESP_FAIL && sms::parse_send_reply(response).cms_error == 321);
    const bool reused = verified == ESP_OK && !current.empty() && current != pdu;
    MailboxStatus after;
    const auto storage = read_mailbox_status(modem, after);
    // Some firmware returns a bare ERROR for an empty index.
    const bool freed = verified == ESP_FAIL && response.find("+CMS ERROR:") == std::string::npos &&
        response.find("+CME ERROR:") == std::string::npos && storage == ESP_OK && status.read.name[0] &&
        std::strcmp(status.read.name, after.read.name) == 0 && after.read.used < status.read.used;
    const bool success = missing || reused || freed;
    ESP_LOG_LEVEL(success ? ESP_LOG_INFO : ESP_LOG_WARN, "S31_SMS",
                  "delete index=%d verify=%s", index,
                  reused ? "slot-reused" : (success ? "removed" :
                    (verified == ESP_OK && current == pdu ? "unchanged" : "unverified")));
    if (storage == ESP_OK) {
        status = after;
        log_mailbox_status(status);
    }
    return success ? ESP_OK : (verified == ESP_OK ? ESP_ERR_INVALID_RESPONSE : verified);
}

void reclaim_inbox_space(UartEthModem &modem, MailboxStatus &status)
{
    using namespace mypaper::board::s31;
    // CMGR/CMGD operate on the read store. Only modify it when it is also
    // the receive store, so freeing slots actually helps incoming delivery.
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (std::strcmp(status.read.name, status.receive.name) != 0 ||
            status.receive.slots < 2 || status.receive.slots - status.receive.used >= 2 ||
            phone::busy() || phone::incoming_check_pending() || sms::has_pending_work()) return;

        ml307_sms_message_t oldest{};
        bool found = false;
        std::string pdu;
        unsigned seen = 0;
        const auto scanned = visit_mailbox(modem, status, seen, [&](int index, const std::string &response) {
            ml307_sms_message_t message{};
            if (!decode_read(response, index, message) || message.outgoing ||
                (found && message.sort_key >= oldest.sort_key)) return;
            const auto body = readback_pdu(response);
            if (body.empty()) return;
            oldest = message;
            pdu = body;
            found = true;
        });
        if (scanned != ESP_OK || !found) return;

        const auto result = sms_archive::save_then_reclaim(oldest, pdu, [&] {
            return remove_slot(modem, oldest.index, pdu, status);
        });
        if (result != ESP_OK) {
            ESP_LOGW("S31_SMS", "archive/reclaim stopped: index=%d result=%s",
                     oldest.index, esp_err_to_name(result));
            return;
        }
        ESP_LOGI("S31_SMS", "archived SMS and reclaimed modem slot=%d", oldest.index);
    }
}

esp_err_t execute(UartEthModem &modem, Request &job, bool &pdu_ready)
{
    std::string response;
    switch (job.op) {
        case Operation::List: {
            const auto indexed = list_by_index(modem, job);
            if (indexed != ESP_ERR_INVALID_RESPONSE && indexed != ESP_ERR_NOT_SUPPORTED &&
                indexed != ESP_FAIL) return indexed;
            if (mypaper::board::s31::phone::incoming_check_pending()) return ESP_ERR_INVALID_STATE;
            // Use the bulk command for firmware that rejects indexed reads.
            const auto bulk = send(modem, "AT+CMGL=4", response, 12000);
            if (bulk == ESP_OK)
                sms_pdu::parse_list(response, job.messages, job.capacity, job.count, "+CMGL:", true);
            ESP_LOG_LEVEL(bulk == ESP_OK ? ESP_LOG_INFO : ESP_LOG_WARN, "S31_SMS",
                "bulk fallback: index=%s result=%s bytes=%zu shown=%zu", esp_err_to_name(indexed),
                esp_err_to_name(bulk), response.size(), *job.count);
            return bulk;
        }
        case Operation::Read: {
            const auto err = send(modem, "AT+CMGR=" + std::to_string(job.index), response);
            if (err != ESP_OK) return err;
            return decode_read(response, job.index, *job.messages) ? ESP_OK : ESP_ERR_NOT_FOUND;
        }
        case Operation::Send: {
            const auto result = modem.SendSms(job.address, job.text, pdu_ready);
            if (result == ESP_ERR_NOT_SUPPORTED) {
                const auto revision = modem.GetModuleRevision();
                ESP_LOGW("S31_SMS", "SMS send unavailable: firmware=%.80s",
                         revision.empty() ? "unknown" : revision.c_str());
            }
            return result;
        }
        case Operation::Remove: {
            auto status = mailbox_known ? last_mailbox : MailboxStatus{};
            return remove_slot(modem, job.index, {}, status, &job);
        }
        case Operation::Clock: {
            const auto now = std::time(nullptr);
            if (now >= 1577836800LL) {
                *job.utc = now;
                return ESP_OK;
            }
            const auto err = send(modem, "AT+CCLK?", response);
            if (err != ESP_OK) return err;
            const auto label = response.find("+CCLK:");
            if (label == std::string::npos) return ESP_ERR_INVALID_RESPONSE;
            const auto start = response.find('"', label);
            if (start == std::string::npos) return ESP_ERR_INVALID_RESPONSE;
            const auto end = response.find('"', start + 1);
            if (end == std::string::npos ||
                !time_basis_parse_modem_clock(response.substr(start + 1, end - start - 1).c_str(), job.utc) ||
                *job.utc < 1577836800LL) {
                *job.utc = 0;
                return ESP_ERR_INVALID_RESPONSE;
            }
            return ESP_OK;
        }
    }
    return ESP_ERR_INVALID_ARG;
}
}

namespace mypaper::board::s31::sms {
SendReply parse_send_reply(std::string_view response, std::string_view reference_label)
{
    SendReply reply;
    while (!response.empty()) {
        const auto end = response.find_first_of("\r\n");
        auto line = response.substr(0, end);
        const auto first = line.find_first_not_of(" \t");
        if (first != std::string_view::npos) {
            line = line.substr(first, line.find_last_not_of(" \t") - first + 1);
            if (line == ">") reply.prompt = true;
            else if (line == "OK") reply.ok = true;
            else if (line == "ERROR" || line.starts_with("+CMS ERROR:") ||
                     line.starts_with("+CME ERROR:")) {
                const bool cms = line.starts_with("+CMS ERROR:");
                const auto start = cms ? line.find_first_not_of(" \t", sizeof("+CMS ERROR:") - 1)
                                       : std::string_view::npos;
                reply.error |= (end != std::string_view::npos || line == "ERROR" ||
                                (cms && start != std::string_view::npos) ||
                                (line.starts_with("+CME ERROR:") && line.size() > sizeof("+CME ERROR:") - 1));
                if (cms) {
                    if (start != std::string_view::npos) {
                        int code = 0;
                        const auto result = std::from_chars(line.data() + start, line.data() + line.size(), code);
                        if (result.ec == std::errc{}) reply.cms_error = code;
                    }
                }
            } else if (line.starts_with(reference_label)) {
                const auto start = line.find_first_not_of(" \t", reference_label.size());
                if (start != std::string_view::npos) {
                    int reference = 0;
                    const auto *last = line.data() + line.size();
                    const auto result = std::from_chars(line.data() + start, last, reference);
                    const auto suffix = line.find_first_not_of(" \t", result.ptr - line.data());
                    const bool draft_index = reference_label == "+CMGW:";
                    const int max_reference = draft_index ? 65535 : 255;
                    const bool complete = draft_index ? end != std::string_view::npos &&
                                                       suffix == std::string_view::npos
                                                      : suffix == std::string_view::npos || line[suffix] == ',';
                    if (result.ec == std::errc{} && reference >= 0 && reference <= max_reference && complete)
                        reply.reference = reference;
                }
            }
        }
        if (end == std::string_view::npos) break;
        response.remove_prefix(end + 1);
    }
    return reply;
}

bool matches_stored_draft(std::string_view response, std::string_view pdu)
{
    constexpr std::string_view label = "+CMGR:";
    const auto header = response.find(label);
    if (header == std::string_view::npos) return false;
    const auto header_end = response.find_first_of("\r\n", header);
    const auto status = response.find_first_not_of(" \t", header + label.size());
    if (header_end == std::string_view::npos || status >= header_end ||
        !response.substr(status, header_end - status).starts_with("2,")) return false;

    const auto readback = readback_pdu(response);
    // Storage may prepend its own SMS centre address. Compare the TPDU,
    // which contains the destination and body, independent of that prefix.
    const auto tpdu = [](std::string_view packet) -> std::string_view {
        if (packet.size() < 2 || packet.size() % 2) return {};
        unsigned smsc = 0;
        const char *size_end = packet.data() + 2;
        const auto parsed = std::from_chars(packet.data(), size_end, smsc, 16);
        const size_t offset = (1 + smsc) * 2;
        if (parsed.ec != std::errc{} || parsed.ptr != size_end || offset >= packet.size()) return {};
        return packet.substr(offset);
    };
    const auto expected = tpdu(pdu), actual = tpdu(readback);
    return !expected.empty() && expected.size() == actual.size() &&
        std::equal(actual.begin(), actual.end(), expected.begin(), [](unsigned char a, unsigned char b) {
            return std::toupper(a) == std::toupper(b);
        });
}

bool observe_urc(std::string_view response)
{
    // The modem's AT transport may prefix URCs with framing whitespace or
    // append them to a previous response in the same payload.
    constexpr std::string_view marker = "+CMTI:";
    unsigned count = 0;
    for (auto pos = response.find(marker); pos != std::string_view::npos;
         pos = response.find(marker, pos + marker.size())) ++count;
    if (!count) return false;
    notify_new_sms(count);
    request_mailbox_check();
    ESP_LOGI("S31_SMS", "NT26 new-message indications=%u", count);
    return true;
}

void request_mailbox_check() { mailbox_check_requested.store(true); }
bool mailbox_check_pending() { return mailbox_check_requested.load() || mailbox_check_running.load(); }

void service_alert()
{
    const auto revision = receive_revision.load();
    if (revision == alerted_revision.load()) return;
    const bool in_call = phone::busy();
    if (!in_call && phone::incoming_check_pending()) return;
    if (!in_call) {
        if (sms_vibration_enabled()) vibration::alert_sms();
        sms_notification_start();
    }
    alerted_revision.store(revision);
}

bool alert_pending()
{
    return alerted_revision.load() != receive_revision.load() ||
           vibration::sms_alert_active() || sms_notification_active();
}

uint32_t received_revision() { return receive_revision.load(); }

bool has_pending_work()
{
    std::lock_guard<std::mutex> lock(request_mutex);
    return pending != nullptr;
}

esp_err_t delete_selected(int index, const char *address, const char *text, int64_t sort_key)
{
    if (index < 0 || !address || !text) return ESP_ERR_INVALID_ARG;
    Request job{Operation::Remove};
    job.index = index;
    job.address = address;
    job.text = text;
    job.sort_key = sort_key;
    return submit(job);
}

void service(UartEthModem *modem, bool allow_commands)
{
    static bool pdu_ready = false, notification_ready = false;
    static int64_t retry_at = 0, next_mailbox_check = 0;
    const bool online = modem && modem->IsInitialized() && modem->GetSimSlot() == 0;
    ready.store(online);
    if (!online) {
        pdu_ready = notification_ready = false;
        retry_at = next_mailbox_check = 0;
        mailbox_known = false;
        mailbox_check_requested.store(false);
    }
    Request *job = nullptr;
    {
        std::lock_guard<std::mutex> lock(request_mutex);
        job = pending;
        if (job) {
            job->taken = true;
            request_changed.notify_all();
        }
    }
    esp_err_t init = pdu_ready && online && allow_commands ? ESP_OK : ESP_ERR_INVALID_STATE;
    const auto now = esp_timer_get_time();
    if (online && allow_commands && ((!pdu_ready && job) ||
        ((!pdu_ready || !notification_ready) && now >= retry_at))) {
        retry_at = now + 30000000;
        std::string response;
        if (!pdu_ready) {
            init = send(*modem, "AT+CMGF=0", response);
            pdu_ready = init == ESP_OK;
            if (!pdu_ready) ESP_LOGW("S31_SMS", "PDU configuration failed: %s", esp_err_to_name(init));
        }
        if (pdu_ready && !notification_ready) {
            const auto cnmi = send(*modem, "AT+CNMI=2,1,0,0,0", response, 1500);
            notification_ready = cnmi == ESP_OK;
            ESP_LOG_LEVEL(notification_ready ? ESP_LOG_INFO : ESP_LOG_WARN, "S31_SMS",
                "receive notification setup: %s", esp_err_to_name(cnmi));
        }
    }
    if (!job) {
        if (init == ESP_OK && !phone::incoming_check_pending() &&
            (now >= next_mailbox_check || mailbox_check_requested.load())) {
            mailbox_check_running.store(true);
            mailbox_check_requested.exchange(false);
            check_mailbox(*modem);
            next_mailbox_check = esp_timer_get_time() + mailbox_check_interval_us;
            mailbox_check_running.store(false);
        }
        return;
    }
    const auto result = init == ESP_OK ? execute(*modem, *job, pdu_ready) : init;
    {
        std::lock_guard<std::mutex> lock(request_mutex);
        pending = nullptr;
        job->result = result;
        job->done = true;
        request_changed.notify_all();
    }
}
}

extern "C" bool ml307_sms_is_ready() { return ready.load(); }
extern "C" bool ml307_sms_take_new_message_hint() { return new_message.exchange(false); }

extern "C" esp_err_t ml307_sms_list(ml307_sms_message_t *messages, size_t capacity, size_t *count)
{
    if (!messages || !capacity || !count) return ESP_ERR_INVALID_ARG;
    *count = 0;
    Request job{Operation::List};
    job.messages = messages;
    job.capacity = capacity;
    job.count = count;
    return submit(job);
}

extern "C" esp_err_t ml307_sms_read(int index, ml307_sms_message_t *message)
{
    if (index < 0 || !message) return ESP_ERR_INVALID_ARG;
    Request job{Operation::Read};
    job.index = index;
    job.messages = message;
    return submit(job);
}

extern "C" esp_err_t ml307_sms_send(const char *address, const char *text)
{
    if (!address || !text) return ESP_ERR_INVALID_ARG;
    Request job{Operation::Send};
    job.address = address;
    job.text = text;
    return submit(job);
}

extern "C" esp_err_t ml307_sms_delete(int index)
{
    if (index < 0) return ESP_ERR_INVALID_ARG;
    Request job{Operation::Remove};
    job.index = index;
    return submit(job);
}

extern "C" esp_err_t ml307_sms_get_time_utc(int64_t *utc_seconds)
{
    if (!utc_seconds) return ESP_ERR_INVALID_ARG;
    Request job{Operation::Clock};
    job.utc = utc_seconds;
    return submit(job);
}

extern "C" esp_err_t ml307_sms_get_time(char *timestamp, size_t capacity, int64_t *sort_key)
{
    if (!timestamp || !capacity || !sort_key) return ESP_ERR_INVALID_ARG;
    timestamp[0] = '\0';
    *sort_key = 0;
    int64_t utc_seconds = 0;
    const auto err = ml307_sms_get_time_utc(&utc_seconds);
    if (err != ESP_OK) return err;
    return time_basis_format_utc(utc_seconds, timestamp, capacity, sort_key)
        ? ESP_OK : ESP_ERR_INVALID_SIZE;
}
