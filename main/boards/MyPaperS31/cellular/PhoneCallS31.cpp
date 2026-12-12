#include "PhoneCallS31.h"
#include "NotificationsS31.h"

#include "audio/S31CallAudio.h"
#include "audio/phone_ringtone.h"
#include "boards/MyPaperS31/VibrationS31.h"
#include "modem/cellular_network.h"
#include "uart_eth_modem.h"
#include "wifi/wifi_setting.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <sys/stat.h>

namespace mypaper::board::s31::phone {
namespace {
constexpr const char *tag = "S31_PHONE";
constexpr const char *history_path = "/sdcard/.reader/s31-calls.tsv";
constexpr int64_t poll_us = 1500000, setup_us = 15000000;
constexpr uint32_t query_ms = 3000, dial_ms = 10000, hangup_ms = 4000;
constexpr size_t max_history = 100;
constexpr uint32_t control_ms = 1500;
constexpr int single_volume_parameter = -1, unknown_volume_device = -2;

std::mutex snapshot_mutex, history_mutex;
Snapshot current;
std::array<char, 16> queued_tones;
size_t tones_pending = 0;
int volume_requested = -1, volume_confirmed = 70;
std::atomic<bool> cancel_requested{false};
std::atomic<bool> ring_hint{false};
bool answer_requested = false, incoming_responded = false;
Record outgoing;
int64_t request_us = 0;

// Worker-owned. Stop/restart waits for this transaction to release the audio.
struct Call {
    bool audio = false;
    bool dialed = false;
    bool ims = false;
    bool seen = false;
    int empty_polls = 0;
    int failures = 0;
    int64_t started_us = 0;
    int64_t next_poll = 0;
    bool volume_range_probed = false, volume_read = false;
    int volume_min = 0, volume_max = 100, volume_level = -1, volume_device = single_volume_parameter;
} call;

enum class Clcc { None, Active, Dialing, Ringing, Incoming };

bool contains(const std::string &response, const char *text) {
    return response.find(text) != std::string::npos;
}

Clcc voice_state(const std::string &response, bool incoming, char *caller = nullptr) {
    for (size_t pos = response.find("+CLCC:"); pos != std::string::npos;
         pos = response.find("+CLCC:", pos + 6)) {
        int id = 0, direction = 0, state = 0, mode = 0;
        if (std::sscanf(response.c_str() + pos, "+CLCC: %d,%d,%d,%d",
                        &id, &direction, &state, &mode) != 4 || direction != int(incoming) || mode != 0) continue;
        if (incoming && (state == 4 || state == 5)) {
            if (caller) {
                const size_t end = response.find_first_of("\r\n", pos);
                const size_t start = response.find('"', pos);
                if (start != std::string::npos && start < end) {
                    const size_t stop = response.find('"', start + 1);
                    if (stop != std::string::npos && stop < end) {
                        const auto number = std::string_view(response).substr(start + 1, stop - start - 1);
                        if (valid_number(number)) {
                            number.copy(caller, max_number);
                            caller[number.size()] = '\0';
                        }
                    }
                }
            }
            return Clcc::Incoming;
        }
        if (state == 0 || state == 1) return Clcc::Active;
        if (state == 2) return Clcc::Dialing;
        if (state == 3) return Clcc::Ringing;
    }
    return Clcc::None;
}

esp_err_t send(UartEthModem &modem, const std::string &command, std::string &response,
               uint32_t timeout) {
    response.clear();
    return modem.SendAtCollectUntil(command, response, timeout, "OK");
}

// All call-state transitions serialize alert changes with the UI's answer
// and reject requests. Playback and the pulse pattern have their own workers.
void set_incoming_alert_locked(bool enabled)
{
    static bool alerting = false;
    if (alerting == enabled) return;
    alerting = enabled;
    if (enabled) {
        vibration::set_incoming_call(phone_incoming_vibration_enabled());
        phone_ringtone_start();
    } else {
        phone_ringtone_stop();
        vibration::set_incoming_call(false);
    }
}

void poll_incoming(UartEthModem *modem, uint32_t timeout_ms)
{
    static int64_t next_poll = 0;
    if (!modem || !modem->IsInitialized() || modem->GetSimSlot() != 0) {
        next_poll = 0;
        return;
    }
    const auto now = esp_timer_get_time();
    const bool hinted = ring_hint.exchange(false);
    if (!timeout_ms && !hinted && now < next_poll) return;
    next_poll = now + 4000000;
    std::string response;
    char caller[max_number + 1]{};
    if (send(*modem, "AT+CLCC", response, timeout_ms ? timeout_ms : query_ms) != ESP_OK ||
        voice_state(response, true, caller) != Clcc::Incoming) return;

    const auto query_ms_elapsed = long((esp_timer_get_time() - now) / 1000);
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    if (current.phase != Phase::Idle) return;
    outgoing = {};
    std::copy_n(caller, sizeof(caller), outgoing.number);
    outgoing.timestamp = std::time(nullptr);
    outgoing.incoming = true;
    cancel_requested.store(false);
    answer_requested = incoming_responded = false;
    call.dialed = call.seen = true;
    call.next_poll = esp_timer_get_time() + poll_us;
    current = {Phase::Incoming, Result::None, 0, current.revision + 1};
    current.incoming = true;
    std::copy_n(caller, sizeof(caller), current.caller);
    set_incoming_alert_locked(true);
    ESP_LOGI(tag, "incoming voice call ready: CLCC=%ld ms hinted=%d",
             query_ms_elapsed, hinted);
}

void publish(Phase phase, Result result = Result::None, bool remote_ended = false) {
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    if (current.phase == phase && current.result == result) return;
    current.missed = phase == Phase::Idle && remote_ended && current.phase == Phase::Incoming &&
                     !incoming_responded && !current.connected_us;
    if (current.missed) notifications::add_missed_call();
    if (phase == Phase::Active && !current.connected_us) current.connected_us = esp_timer_get_time();
    current.phase = phase;
    if (phase != Phase::Active) {
        tones_pending = 0;
        volume_requested = -1;
    }
    current.result = result;
    ++current.revision;
    set_incoming_alert_locked(phase == Phase::Incoming && !cancel_requested.load());
}

void append_record(const Record &record) {
    std::lock_guard<std::mutex> lock(history_mutex);
    mkdir("/sdcard/.reader", 0775);
    FILE *file = std::fopen(history_path, "ab");
    if (!file) {
        ESP_LOGW(tag, "call history unavailable");
        return;
    }
    const int written = std::fprintf(file, "%lld\t%lu\t%s\t%d\n", static_cast<long long>(record.timestamp),
                                     static_cast<unsigned long>(record.duration),
                                     record.number[0] ? record.number : "?",
                                     record.incoming ? (record.answered ? 1 : 2) : 0);
    const int closed = std::fclose(file);
    if (written < 0 || closed != 0) ESP_LOGW(tag, "call history write failed");
}

void finish(Result result, bool remote_ended = false) {
    int64_t connected;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        connected = current.connected_us;
        set_incoming_alert_locked(false);
    }
    if (call.audio && s31_call_audio::stop() != ESP_OK && result == Result::Ended)
        result = Result::AudioFailed;
    if (call.dialed) {
        auto record = outgoing;
        record.answered = connected != 0;
        if (connected) record.duration = (esp_timer_get_time() - connected) / 1000000;
        append_record(record);
    }
    call = {};
    ESP_LOGI(tag, "call completed result=%d", int(result));
    publish(Phase::Idle, result, remote_ended);
}

void end_call(UartEthModem &modem, Result result) {
    const Phase previous = snapshot().phase;
    publish(Phase::Ending);
    std::string response;
    if (send(modem, "ATH", response, hangup_ms) == ESP_OK || contains(response, "NO CARRIER")) {
        finish(result);
        return;
    }

    // If ATH failed but the modem still reports a live call, allow another hangup.
    const auto error = send(modem, "AT+CLCC", response, query_ms);
    if (error == ESP_OK && voice_state(response, outgoing.incoming) != Clcc::None) {
        call.next_poll = esp_timer_get_time() + poll_us;
        cancel_requested.store(false);
        publish(previous, Result::HangupFailed);
        return;
    }
    finish(error == ESP_OK ? result : Result::NetworkLost);
}

void prepare(UartEthModem &modem) {
    const int slot = modem.GetSimSlot();
    if (slot != 0) {
        finish(slot == 1 ? Result::NeedExternalSim : Result::NotReady);
        return;
    }
    std::string response;
    if (send(modem, "AT+CPIN?", response, query_ms) != ESP_OK ||
        !contains(response, "+CPIN: READY")) {
        finish(Result::NotReady);
        return;
    }
    if (cancel_requested.load()) { finish(Result::Ended); return; }

    const auto ims_result = send(modem, "AT+CIREG?", response, query_ms);
    const size_t ims_pos = response.find("+CIREG:");
    int mode = 0, registered = 0;
    call.ims = ims_result == ESP_OK && ims_pos != std::string::npos &&
               std::sscanf(response.c_str() + ims_pos, "+CIREG: %d,%d", &mode, &registered) == 2 &&
               registered == 1;
    ESP_LOGI(tag, "IMS registered=%u", unsigned(call.ims));
    if (cancel_requested.load()) { finish(Result::Ended); return; }

    if (s31_call_audio::start() != ESP_OK) { finish(Result::AudioFailed); return; }
    call.audio = true;
    if (cancel_requested.load()) { finish(Result::Ended); return; }

    publish(Phase::Dialing);
    outgoing.timestamp = std::time(nullptr);
    call.dialed = true;
    const auto err = send(modem, std::string("ATD") + outgoing.number + ';', response, dial_ms);
    if (contains(response, "BUSY")) {
        finish(Result::Busy);
    } else if (contains(response, "NO CARRIER") || contains(response, "NO ANSWER") ||
               contains(response, "NO DIALTONE") || contains(response, "ERROR") ||
               (err != ESP_OK && err != ESP_ERR_TIMEOUT)) {
        finish(call.ims ? Result::DialFailed : Result::NoVolte);
    } else {
        // A late ATD acknowledgement is not needed to check the actual call state.
        call.started_us = call.next_poll = esp_timer_get_time();
    }
}

void poll(UartEthModem &modem) {
    std::string response;
    if (send(modem, "AT+CLCC", response, query_ms) != ESP_OK) {
        if (contains(response, "NO CARRIER")) finish(Result::Ended, true);
        else if (++call.failures >= 3) end_call(modem, Result::NetworkLost);
        return;
    }
    call.failures = 0;
    char caller[max_number + 1]{};
    const auto state = voice_state(response, outgoing.incoming, caller);
    if (state == Clcc::Incoming && caller[0]) {
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        if (std::string_view(current.caller) != caller) {
            std::copy_n(caller, sizeof(caller), outgoing.number);
            std::copy_n(caller, sizeof(caller), current.caller);
            ++current.revision;
        }
    }
    if (state == Clcc::Incoming && snapshot().phase == Phase::Answering &&
        esp_timer_get_time() - call.started_us >= setup_us) {
        s31_call_audio::stop();
        call.audio = false;
        publish(Phase::Incoming, Result::DialFailed);
    }
    if (state != Clcc::None) {
        call.seen = true;
        call.empty_polls = 0;
        if (state == Clcc::Active) publish(Phase::Active);
        else if (state == Clcc::Ringing) publish(Phase::Ringing);
        return;
    }
    if (call.seen && (contains(response, "NO CARRIER") || ++call.empty_polls >= 2)) {
        finish(Result::Ended, true);
    } else if (!call.seen && esp_timer_get_time() - call.started_us >= setup_us) {
        end_call(modem, call.ims ? Result::DialFailed : Result::NoVolte);
    }
}
bool send_next_tone(UartEthModem &modem)
{
    char digit = 0;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        if (!tones_pending || cancel_requested.load()) return false;
        digit = queued_tones.front();
        std::move(queued_tones.begin() + 1, queued_tones.begin() + tones_pending, queued_tones.begin());
        --tones_pending;
    }
    std::string response;
    const auto result = send(modem, std::string("AT+VTS=") + digit, response, control_ms);
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        ++current.tone_revision;
        current.last_tone = digit;
        current.tone_sent = result == ESP_OK;
        // If a key failed, later keys could select a different IVR option.
        if (!current.tone_sent) tones_pending = 0;
    }
    ESP_LOGI(tag, "DTMF result=%s", esp_err_to_name(result));
    return true;
}

int volume_percent(int level)
{
    const int span = call.volume_max - call.volume_min;
    return std::clamp(((level - call.volume_min) * 100 + span / 2) / span, 0, 100);
}

int current_volume_level(const std::string &response)
{
    int level = -1;
    const auto pos = response.find("+CLVL:");
    if (pos == std::string::npos ||
        std::sscanf(response.c_str() + pos, "+CLVL: %d", &level) != 1 ||
        level < call.volume_min || level > call.volume_max) return -1;
    return level;
}

void probe_volume_range(UartEthModem &modem)
{
    call.volume_range_probed = true;
    std::string response;
    const auto range = send(modem, "AT+CLVL=?", response, control_ms);
    if (range == ESP_OK) {
        int range_count = 0;
        for (auto pos = response.find('('); pos != std::string::npos; pos = response.find('(', pos + 1)) {
            int low = 0, high = 0;
            if (std::sscanf(response.c_str() + pos, "(%d-%d", &low, &high) == 2 &&
                low >= 0 && high > low && high <= 255) {
                call.volume_min = low;
                call.volume_max = high;
                ++range_count;
            }
        }
        // Some EC7xx AT firmwares expose both a device type and a level.
        if (range_count >= 2) call.volume_device = unknown_volume_device;
    }
}

void read_volume(UartEthModem &modem)
{
    call.volume_read = true;
    std::string response;
    const auto result = send(modem, "AT+CLVL?", response, control_ms);
    if (result == ESP_OK) {
        call.volume_level = current_volume_level(response);
        if (call.volume_level >= 0) {
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            volume_confirmed = volume_percent(call.volume_level);
        }
    }
    ESP_LOGI(tag, "call volume query: level=%d range=%d..%d result=%s",
             call.volume_level, call.volume_min, call.volume_max, esp_err_to_name(result));
}

esp_err_t set_modem_volume(UartEthModem &modem, int level)
{
    std::string response;
    if (call.volume_device == single_volume_parameter) {
        const auto result = send(modem, "AT+CLVL=" + std::to_string(level), response, control_ms);
        if (result != ESP_FAIL || cancel_requested.load()) return result;
        call.volume_device = unknown_volume_device;
    }
    if (call.volume_device == unknown_volume_device) {
        // The board switches the amplifier externally. Keep the modem's
        // current output profile, or use its default profile when unreported.
        call.volume_device = 0;
        if (send(modem, "AT+CHFA?", response, control_ms) == ESP_OK) {
            const auto pos = response.find("+CHFA:");
            int device = -1;
            if (pos != std::string::npos && std::sscanf(response.c_str() + pos, "+CHFA: %d", &device) == 1 &&
                device >= 0 && device <= 3) call.volume_device = device;
        }
    }
    if (cancel_requested.load()) return ESP_ERR_INVALID_STATE;
    return send(modem, "AT+CLVL=" + std::to_string(call.volume_device) + ',' +
                std::to_string(level), response, control_ms);
}

void service_volume(UartEthModem &modem)
{
    // Separate the two queries so a DTMF key or hangup can run between them.
    if (!call.volume_range_probed) {
        probe_volume_range(modem);
        return;
    }
    if (!call.volume_read) {
        read_volume(modem);
        return;
    }
    int percent = -1;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        if (cancel_requested.load()) return;
        percent = volume_requested;
    }
    if (percent < 0) return;
    const int level = call.volume_min + ((call.volume_max - call.volume_min) * percent + 50) / 100;
    const auto result = level == call.volume_level ? ESP_OK : set_modem_volume(modem, level);
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        if (result == ESP_OK) {
            call.volume_level = level;
            volume_confirmed = percent;
        }
        if (volume_requested == percent) volume_requested = -1;
    }
    ESP_LOGI(tag, "call volume set: percent=%d level=%d device=%d result=%s",
             percent, level, call.volume_device, esp_err_to_name(result));
}
} // namespace

bool valid_number(std::string_view number) {
    if (number.empty() || number.size() > max_number) return false;
    bool digit = false;
    for (size_t i = 0; i < number.size(); ++i) {
        const char c = number[i];
        if (c >= '0' && c <= '9') digit = true;
        else if (c != '*' && c != '#' && !(c == '+' && i == 0)) return false;
    }
    return digit;
}

Result dial(std::string_view number) {
    if (!valid_number(number)) return Result::DialFailed;
    if (wifi_setting_airplane_mode()) return Result::NeedCellular;
    cellular_status_t status{};
    cellular_network_get_status(&status);
    if (status.requested_slot == 1 || (status.requested_slot < 0 && status.sim_slot == 1))
        return Result::NeedExternalSim;
    if (busy() || ring_hint.load()) return Result::Busy;
    if (cellular_network_start() != ESP_OK) return Result::NotReady;
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    if (current.phase != Phase::Idle) return Result::Busy;
    outgoing = {};
    number.copy(outgoing.number, max_number);
    cancel_requested.store(false);
    request_us = esp_timer_get_time();
    current = {Phase::Preparing, Result::None, 0, current.revision + 1};
    return Result::None;
}

void hangup() {
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    if (current.phase != Phase::Idle) {
        if (current.incoming) incoming_responded = true;
        cancel_requested.store(true);
        set_incoming_alert_locked(false);
        tones_pending = 0;
        volume_requested = -1;
    }
}

esp_err_t queue_tone(char digit)
{
    if ((digit < '0' || digit > '9') && digit != '*' && digit != '#') return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    if (current.phase != Phase::Active || cancel_requested.load()) return ESP_ERR_INVALID_STATE;
    if (tones_pending == queued_tones.size()) return ESP_ERR_NO_MEM;
    queued_tones[tones_pending++] = digit;
    return ESP_OK;
}

int call_volume()
{
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    if (current.phase != Phase::Active) return -1;
    return volume_requested >= 0 ? volume_requested : volume_confirmed;
}

esp_err_t set_call_volume(int percent)
{
    if (percent < 0 || percent > 100) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    if (current.phase != Phase::Active || cancel_requested.load()) return ESP_ERR_INVALID_STATE;
    if (percent != (volume_requested >= 0 ? volume_requested : volume_confirmed))
        volume_requested = percent;
    return ESP_OK;
}

Snapshot snapshot() {
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    return current;
}

bool busy() { return snapshot().phase != Phase::Idle; }

bool answer()
{
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    if (current.phase != Phase::Incoming || cancel_requested.load()) return false;
    answer_requested = incoming_responded = true;
    current.phase = Phase::Answering;
    current.result = Result::None;
    set_incoming_alert_locked(false);
    ++current.revision;
    return true;
}

void request_incoming_check() { ring_hint.store(true); }
bool incoming_check_pending() { return ring_hint.load(); }

bool observe_incoming_urc(std::string_view response)
{
    while (!response.empty()) {
        const auto end = response.find_first_of("\r\n");
        auto line = response.substr(0, end);
        const auto first = line.find_first_not_of(" \t");
        if (first != std::string_view::npos) {
            line.remove_prefix(first);
            if (line == "RING" || line.starts_with("+CRING:") || line.starts_with("+CLIP:"))
                return !ring_hint.exchange(true);
        }
        if (end == std::string_view::npos) break;
        response.remove_prefix(end + 1);
    }
    return false;
}

void service(UartEthModem *modem, bool cellular_enabled, uint32_t incoming_timeout_ms) {
    const auto state = snapshot();
    if (state.phase == Phase::Idle) {
        poll_incoming(cellular_enabled ? modem : nullptr, incoming_timeout_ms);
        return;
    }
    if (!cellular_enabled || cancel_requested.load()) {
        if (call.dialed && modem) end_call(*modem, Result::Ended);
        else finish(Result::Ended);
        return;
    }

    const auto now = esp_timer_get_time();
    if (state.phase == Phase::Preparing) {
        if (modem && modem->IsInitialized()) prepare(*modem);
        else if (now - request_us >= setup_us) finish(Result::NotReady);
    } else if (!modem) {
        finish(Result::NetworkLost);
    } else if (state.phase == Phase::Answering && !call.audio) {
        {
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            if (!answer_requested) return;
            answer_requested = false;
        }
        if (s31_call_audio::start() != ESP_OK) {
            publish(Phase::Incoming, Result::AudioFailed);
            return;
        }
        call.audio = true;
        if (cancel_requested.load()) return;
        std::string response;
        const auto err = send(*modem, "ATA", response, dial_ms);
        if (contains(response, "NO CARRIER")) {
            finish(Result::Ended);
            return;
        }
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            s31_call_audio::stop();
            call.audio = false;
            publish(Phase::Incoming, Result::DialFailed);
        }
        call.started_us = call.next_poll = esp_timer_get_time();
    } else if (now >= call.next_poll) {
        call.next_poll = now + poll_us;
        poll(*modem);
    } else if (state.phase == Phase::Active && !call.empty_polls && !call.failures) {
        if (!send_next_tone(*modem)) service_volume(*modem);
    }
}

std::vector<Record> history() {
    std::lock_guard<std::mutex> lock(history_mutex);
    std::deque<Record> records;
    FILE *file = std::fopen(history_path, "rb");
    if (!file) return {};
    char line[96];
    while (std::fgets(line, sizeof(line), file)) {
        Record record;
        long long timestamp = 0;
        unsigned long duration = 0;
        int direction = 0;
        if (std::sscanf(line, "%lld\t%lu\t%32s\t%d", &timestamp, &duration, record.number, &direction) < 3 ||
            (!valid_number(record.number) && !(direction && std::string_view(record.number) == "?"))) continue;
        record.incoming = direction != 0;
        record.answered = direction == 1;
        if (record.number[0] == '?') record.number[0] = '\0';
        record.timestamp = timestamp;
        record.duration = duration;
        records.push_front(record);
        if (records.size() > max_history) records.pop_back();
    }
    std::fclose(file);
    return {records.begin(), records.end()};
}
} // namespace mypaper::board::s31::phone
