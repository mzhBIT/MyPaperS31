#include "SmsArchiveS31.h"

#include "modem/SmsPdu.h"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace mypaper::board::s31::sms_archive {
namespace {
constexpr char directory[] = "/sdcard/.reader/sms/archive";
constexpr char temporary[] = "/sdcard/.reader/sms/archive/pending.tmp";
constexpr size_t max_pdu_chars = 512;
std::mutex transaction;

uint64_t record_id(int index, std::string_view pdu)
{
    uint64_t hash = 14695981039346656037ULL ^ unsigned(index);
    for (unsigned char byte : pdu) hash = (hash ^ byte) * 1099511628211ULL;
    return hash ? hash : 1;
}

std::string record_path(uint64_t id)
{
    char path[96];
    std::snprintf(path, sizeof(path), "%s/%016llx.txt", directory, static_cast<unsigned long long>(id));
    return path;
}

bool read_record(const char *path, int &index, bool &unread, std::string &pdu)
{
    FILE *file = std::fopen(path, "rb");
    if (!file) return false;
    char header[48]{}, line[max_pdu_chars + 2]{};
    int flag = 0;
    const bool ok = std::fgets(header, sizeof(header), file) &&
                    std::sscanf(header, "MYPAPER-SMS-1 %d %d", &index, &flag) == 2 &&
                    index >= 0 && (flag == 0 || flag == 1) &&
                    std::fgets(line, sizeof(line), file);
    std::fclose(file);
    if (!ok) return false;
    const auto end = std::strcspn(line, "\r\n");
    if (!end || !line[end]) return false;
    unread = flag != 0;
    pdu.assign(line, end);
    return true;
}

bool write_record(const std::string &path, const ml307_sms_message_t& message, std::string_view pdu)
{
    int index = -1;
    bool unread = false;
    std::string existing;
    if (read_record(path.c_str(), index, unread, existing)) {
        return index == message.index && existing == pdu;
    }

    struct stat stored{};
    if (::stat(path.c_str(), &stored) == 0 || errno != ENOENT) return false;
    mkdir("/sdcard/.reader", 0775);
    mkdir("/sdcard/.reader/sms", 0775);
    mkdir(directory, 0775);
    FILE *file = std::fopen(temporary, "wb");
    if (!file) return false;
    const bool written = std::fprintf(file, "MYPAPER-SMS-1 %d %d\n%.*s\n\n%s\n%s\n%s\n",
        message.index, message.unread, int(pdu.size()), pdu.data(),
        message.address, message.timestamp, message.text) > 0;
    const bool synced = written && std::fflush(file) == 0 && ::fsync(::fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    if (!synced || !closed || std::rename(temporary, path.c_str()) != 0) {
        std::remove(temporary);
        return false;
    }

    // Verify the committed file before releasing the modem's only copy.
    return read_record(path.c_str(), index, unread, existing) &&
           index == message.index && existing == pdu;
}
}

esp_err_t save_then_reclaim(const ml307_sms_message_t& message, std::string_view pdu,
                            const std::function<esp_err_t()>& reclaim)
{
    if (message.index < 0 || pdu.empty() || pdu.size() > max_pdu_chars) return ESP_ERR_INVALID_ARG;
    std::lock_guard lock(transaction);
    if (!write_record(record_path(record_id(message.index, pdu)), message, pdu)) return ESP_ERR_INVALID_STATE;
    return reclaim();
}

void load_newest(ml307_sms_message_t* messages, size_t capacity, size_t& count)
{
    DIR *dir = ::opendir(directory);
    if (!dir) return;
    const size_t live_count = count;
    while (const auto *entry = ::readdir(dir)) {
        const std::string_view name(entry->d_name);
        if (name.size() != 20 || !name.ends_with(".txt")) continue;
        uint64_t id = 0;
        const char *end = name.data() + 16;
        const auto parsed = std::from_chars(name.data(), end, id, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !id) continue;

        ml307_sms_message_t message{};
        bool unread = false;
        std::string pdu;
        if (!read_record(record_path(id).c_str(), message.index, unread, pdu) ||
            record_id(message.index, pdu) != id || !sms_pdu::parse_pdu(pdu, &message)) continue;
        const auto *live = std::find_if(messages, messages + live_count, [&](const auto &item) {
            return item.index == message.index && item.sort_key == message.sort_key &&
                   std::strcmp(item.address, message.address) == 0 &&
                   std::strcmp(item.text, message.text) == 0;
        });
        if (live != messages + live_count) continue;
        message.index = -1;
        message.unread = unread;
        message.archive_id = id;
        if (count < capacity) messages[count++] = message;
        else if (count > live_count) {
            const auto oldest = std::min_element(messages + live_count, messages + count,
                [](const auto &a, const auto &b) { return a.sort_key < b.sort_key; });
            if (message.sort_key >= oldest->sort_key) *oldest = message;
        }
    }
    ::closedir(dir);
}

esp_err_t remove(uint64_t id)
{
    if (!id) return ESP_ERR_INVALID_ARG;
    std::lock_guard lock(transaction);
    if (std::remove(record_path(id).c_str()) == 0) return ESP_OK;
    return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
}
}
