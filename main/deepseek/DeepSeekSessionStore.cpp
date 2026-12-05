#include "deepseek/DeepSeekSessionStore.h"

#include "storage/app_paths.h"

#include <M5Unified.h>
#include <dirent.h>
#include <esp_log.h>
#include <esp_random.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace {

constexpr const char *TAG = "DEEPSEEK_STORE";

std::string join_path(const std::string &left, const char *right)
{
    return left + "/" + right;
}

std::string session_dir(const std::string &id)
{
    return std::string(app_paths::deepseek_sessions_dir()) + "/" + id;
}

uint64_t rtc_stamp()
{
    auto dt = M5.Rtc.getDateTime();
    return static_cast<uint64_t>(dt.date.year) * 10000000000ULL +
           static_cast<uint64_t>(dt.date.month) * 100000000ULL +
           static_cast<uint64_t>(dt.date.date) * 1000000ULL +
           static_cast<uint64_t>(dt.time.hours) * 10000ULL +
           static_cast<uint64_t>(dt.time.minutes) * 100ULL +
           static_cast<uint64_t>(dt.time.seconds);
}

std::string field_escape(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    return out;
}

std::string field_unescape(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    bool escaped = false;
    for (char c : value) {
        if (!escaped && c == '\\') {
            escaped = true;
            continue;
        }
        if (escaped) {
            if (c == 'n') out.push_back('\n');
            else if (c == 'r') out.push_back('\r');
            else if (c == 't') out.push_back('\t');
            else out.push_back(c);
            escaped = false;
        } else {
            out.push_back(c);
        }
    }
    if (escaped) out.push_back('\\');
    return out;
}

std::string json_escape(const std::string &value)
{
    std::string out;
    out.reserve(value.size() + 16);
    for (unsigned char c : value) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c >= 0x20) out.push_back(static_cast<char>(c));
            break;
        }
    }
    return out;
}

bool parse_json_string(const std::string &line, const char *key, std::string *value)
{
    std::string marker = std::string("\"") + key + "\":\"";
    size_t pos = line.find(marker);
    if (pos == std::string::npos) return false;
    pos += marker.size();
    std::string out;
    bool escaped = false;
    for (; pos < line.size(); ++pos) {
        char c = line[pos];
        if (!escaped && c == '"') {
            *value = std::move(out);
            return true;
        }
        if (!escaped && c == '\\') {
            escaped = true;
            continue;
        }
        if (escaped) {
            if (c == 'n') out.push_back('\n');
            else if (c == 'r') out.push_back('\r');
            else if (c == 't') out.push_back('\t');
            else out.push_back(c);
            escaped = false;
        } else {
            out.push_back(c);
        }
    }
    return false;
}

bool read_line(FILE *file, std::string *line)
{
    line->clear();
    char buffer[512];
    while (fgets(buffer, sizeof(buffer), file)) {
        line->append(buffer);
        if (!line->empty() && line->back() == '\n') {
            line->pop_back();
            if (!line->empty() && line->back() == '\r') line->pop_back();
            return true;
        }
    }
    return !line->empty();
}

bool valid_session_id(const std::string &id)
{
    if (id.empty()) return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_';
    });
}

bool remove_file_if_present(const std::string &path)
{
    if (unlink(path.c_str()) == 0) return true;
    return errno == ENOENT;
}

bool replace_file_contents(const std::string &source, const std::string &target)
{
    FILE *input = fopen(source.c_str(), "rb");
    if (!input) return false;
    FILE *output = fopen(target.c_str(), "wb");
    if (!output) {
        fclose(input);
        return false;
    }

    bool ok = true;
    char buffer[256];
    while (ok) {
        const size_t count = fread(buffer, 1, sizeof(buffer), input);
        if (count != 0 && fwrite(buffer, 1, count, output) != count) ok = false;
        if (count < sizeof(buffer)) {
            if (ferror(input)) ok = false;
            break;
        }
    }
    ok = fclose(output) == 0 && ok;
    ok = fclose(input) == 0 && ok;
    return ok;
}

}  // namespace

bool DeepSeekSessionStore::list(std::vector<DeepSeekSessionMeta> *sessions) const
{
    if (!sessions) return false;
    sessions->clear();
    app_paths::ensure_dir(app_paths::deepseek_sessions_dir());
    DIR *dir = opendir(app_paths::deepseek_sessions_dir());
    if (!dir) return false;
    while (dirent *entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;
        DeepSeekSessionMeta meta;
        if (load_meta(entry->d_name, &meta)) sessions->push_back(std::move(meta));
    }
    closedir(dir);
    std::sort(sessions->begin(), sessions->end(), [](const auto &a, const auto &b) {
        return a.updated > b.updated;
    });
    return true;
}

bool DeepSeekSessionStore::create(const AiModelConfig &model, bool thinking,
                                  DeepSeekSessionMeta *session) const
{
    if (!session) return false;
    app_paths::ensure_dir(app_paths::deepseek_sessions_dir());
    uint64_t stamp = rtc_stamp();
    char id[40];
    snprintf(id, sizeof(id), "%014llu-%08lx",
             static_cast<unsigned long long>(stamp),
             static_cast<unsigned long>(esp_random()));
    *session = {};
    session->id = id;
    session->title = "New Chat";
    session->model = model.ref;
    session->model_id = model.id;
    session->thinking = thinking;
    session->created = stamp;
    session->updated = stamp;
    if (mkdir(session_dir(session->id).c_str(), 0775) != 0) return false;
    return save_meta(*session);
}

bool DeepSeekSessionStore::load_meta(const std::string &id, DeepSeekSessionMeta *session) const
{
    if (!session || id.empty()) return false;
    FILE *file = fopen(join_path(session_dir(id), "meta.tsv").c_str(), "rb");
    if (!file) return false;
    DeepSeekSessionMeta result;
    std::string lines[5];
    bool ok = true;
    for (auto &line : lines) ok = ok && read_line(file, &line);
    std::string thinking;
    bool has_thinking = ok && read_line(file, &thinking);
    std::string model_id;
    if (has_thinking) read_line(file, &model_id);
    fclose(file);
    if (!ok) return false;
    result.id = field_unescape(lines[0]);
    result.title = field_unescape(lines[1]);
    result.model = ai_model_from_storage_id(lines[2]);
    result.model_id = field_unescape(model_id);
    result.created = strtoull(lines[3].c_str(), nullptr, 10);
    result.updated = strtoull(lines[4].c_str(), nullptr, 10);
    if (has_thinking) result.thinking = thinking == "1";
    if (result.id.empty()) result.id = id;
    *session = std::move(result);
    return true;
}

bool DeepSeekSessionStore::load_messages(const std::string &id,
                                         std::vector<DeepSeekMessage> *messages) const
{
    if (!messages) return false;
    messages->clear();
    FILE *file = fopen(join_path(session_dir(id), "messages.jsonl").c_str(), "rb");
    if (!file) return true;
    std::string line;
    while (read_line(file, &line)) {
        DeepSeekMessage message;
        if (parse_json_string(line, "role", &message.role) &&
            parse_json_string(line, "content", &message.content)) {
            (void)parse_json_string(line, "image_path", &message.image_path);
            messages->push_back(std::move(message));
        }
    }
    fclose(file);
    return true;
}

bool DeepSeekSessionStore::remove(const std::string &id) const
{
    if (!valid_session_id(id)) return false;
    const std::string dir = session_dir(id);
    bool ok = remove_file_if_present(join_path(dir, "messages.jsonl"));
    ok = remove_file_if_present(join_path(dir, "meta.tsv.tmp")) && ok;
    ok = remove_file_if_present(join_path(dir, "meta.tsv")) && ok;
    if (rmdir(dir.c_str()) != 0 && errno != ENOENT) ok = false;
    return ok;
}

bool DeepSeekSessionStore::append_message(DeepSeekSessionMeta *session,
                                          const std::string &role,
                                          const std::string &content,
                                          const std::string &image_path) const
{
    if (!session || session->id.empty() || role.empty()) return false;
    const std::string message_path = join_path(session_dir(session->id), "messages.jsonl");
    FILE *file = fopen(message_path.c_str(), "ab");
    if (!file) {
        ESP_LOGE(TAG, "open messages failed path=%s errno=%d (%s)",
                 message_path.c_str(), errno, strerror(errno));
        return false;
    }
    std::string line = "{\"role\":\"" + json_escape(role) +
                       "\",\"content\":\"" + json_escape(content) + "\"";
    if (!image_path.empty()) line += ",\"image_path\":\"" + json_escape(image_path) + "\"";
    line += "}\n";
    bool ok = fwrite(line.data(), 1, line.size(), file) == line.size();
    ok = fclose(file) == 0 && ok;
    if (!ok) {
        ESP_LOGE(TAG, "write messages failed path=%s errno=%d (%s)",
                 message_path.c_str(), errno, strerror(errno));
        return false;
    }
    session->updated = rtc_stamp();
    if (session->title == "New Chat" && role == "user" && !content.empty()) {
        size_t bytes = std::min<size_t>(content.size(), 48);
        while (bytes > 0 && bytes < content.size() &&
               (static_cast<unsigned char>(content[bytes]) & 0xC0) == 0x80) --bytes;
        session->title = content.substr(0, bytes);
    }
    if (!save_meta(*session)) {
        // The message itself is already durable. A stale title/timestamp must
        // not prevent sending the question or append a duplicate on retry.
        ESP_LOGW(TAG, "message saved but metadata update failed session=%s",
                 session->id.c_str());
    }
    return true;
}

bool DeepSeekSessionStore::set_model(DeepSeekSessionMeta *session, const AiModelConfig &model) const
{
    if (!session) return false;
    session->model = model.ref;
    session->model_id = model.id;
    session->updated = rtc_stamp();
    return save_meta(*session);
}

bool DeepSeekSessionStore::set_thinking(DeepSeekSessionMeta *session, bool enabled) const
{
    if (!session) return false;
    session->thinking = enabled;
    session->updated = rtc_stamp();
    return save_meta(*session);
}

bool DeepSeekSessionStore::save_meta(const DeepSeekSessionMeta &session) const
{
    std::string dir = session_dir(session.id);
    std::string path = join_path(dir, "meta.tsv");
    std::string temp = path + ".tmp";
    FILE *file = fopen(temp.c_str(), "wb");
    if (!file) {
        ESP_LOGE(TAG, "open metadata temp failed path=%s errno=%d (%s)",
                 temp.c_str(), errno, strerror(errno));
        return false;
    }
    int written = fprintf(file, "%s\n%s\n%s\n%llu\n%llu\n%d\n%s\n",
                          field_escape(session.id).c_str(),
                          field_escape(session.title).c_str(),
                          ai_model_storage_id(session.model).c_str(),
                          static_cast<unsigned long long>(session.created),
                          static_cast<unsigned long long>(session.updated),
                          session.thinking ? 1 : 0,
                          field_escape(session.model_id).c_str());
    bool ok = written > 0 && fclose(file) == 0;
    if (!ok) {
        ESP_LOGE(TAG, "write metadata failed path=%s errno=%d (%s)",
                 temp.c_str(), errno, strerror(errno));
        remove(temp.c_str());
        return false;
    }
    if (remove(path.c_str()) != 0 && errno != ENOENT) {
        ESP_LOGE(TAG, "remove old metadata failed path=%s errno=%d (%s)",
                 path.c_str(), errno, strerror(errno));
        remove(temp.c_str());
        return false;
    }
    if (rename(temp.c_str(), path.c_str()) != 0) {
        const int replace_errno = errno;
        // ESP-IDF/FatFS may still return EEXIST after unlinking the old
        // directory entry. Fall back to truncating the small metadata file;
        // the durable messages.jsonl file is unaffected either way.
        if (replace_file_contents(temp, path)) {
            remove(temp.c_str());
            ESP_LOGW(TAG, "metadata rename unavailable; replaced in place session=%s errno=%d",
                     session.id.c_str(), replace_errno);
            return true;
        }
        ESP_LOGE(TAG, "replace metadata failed path=%s errno=%d (%s)",
                 path.c_str(), replace_errno, strerror(replace_errno));
        remove(temp.c_str());
        return false;
    }
    return true;
}
