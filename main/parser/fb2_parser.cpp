#include "parser/fb2_parser.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <sys/stat.h>
#include <utime.h>

#include "parser/epub_zip.h"
#include "storage/app_paths.h"

namespace {

constexpr const char *TAG = "FB2";
constexpr uint64_t MAX_FB2_BYTES = 128ULL * 1024ULL * 1024ULL;

std::string lower_ascii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return c < 0x80 ? static_cast<char>(std::tolower(c)) : static_cast<char>(c);
    });
    return value;
}

std::string local_name(std::string value)
{
    const size_t colon = value.find(':');
    if (colon != std::string::npos) value.erase(0, colon + 1);
    return lower_ascii(value);
}

std::string tag_name(const std::string &raw)
{
    size_t pos = 0;
    while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) ++pos;
    if (pos < raw.size() && raw[pos] == '/') ++pos;
    while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) ++pos;
    const size_t start = pos;
    while (pos < raw.size() && !std::isspace(static_cast<unsigned char>(raw[pos])) &&
           raw[pos] != '/' && raw[pos] != '>') ++pos;
    return local_name(raw.substr(start, pos - start));
}

std::string xml_attr(const std::string &raw, const char *wanted)
{
    size_t pos = 0;
    while (pos < raw.size() && !std::isspace(static_cast<unsigned char>(raw[pos]))) ++pos;
    while (pos < raw.size()) {
        while (pos < raw.size() && (std::isspace(static_cast<unsigned char>(raw[pos])) ||
                                    raw[pos] == '/')) ++pos;
        const size_t key_start = pos;
        while (pos < raw.size() && raw[pos] != '=' &&
               !std::isspace(static_cast<unsigned char>(raw[pos])) && raw[pos] != '/') ++pos;
        if (pos == key_start) break;
        const std::string key = local_name(raw.substr(key_start, pos - key_start));
        while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) ++pos;
        if (pos >= raw.size() || raw[pos] != '=') continue;
        ++pos;
        while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) ++pos;
        const char quote = pos < raw.size() && (raw[pos] == '\'' || raw[pos] == '"') ? raw[pos++] : 0;
        const size_t value_start = pos;
        if (quote) while (pos < raw.size() && raw[pos] != quote) ++pos;
        else while (pos < raw.size() && !std::isspace(static_cast<unsigned char>(raw[pos])) &&
                   raw[pos] != '/') ++pos;
        const std::string value = raw.substr(value_start, pos - value_start);
        if (quote && pos < raw.size()) ++pos;
        if (key == wanted) return value;
    }
    return {};
}

void append_utf8(uint32_t cp, std::string *out)
{
    if (cp < 0x80) out->push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        out->push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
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

std::string decode_entities(const std::string &text)
{
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (text[i] != '&') { out.push_back(text[i++]); continue; }
        const size_t semi = text.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 16) { out.push_back(text[i++]); continue; }
        const std::string entity = text.substr(i + 1, semi - i - 1);
        if (entity == "amp") out.push_back('&');
        else if (entity == "lt") out.push_back('<');
        else if (entity == "gt") out.push_back('>');
        else if (entity == "quot") out.push_back('"');
        else if (entity == "apos") out.push_back('\'');
        else if (entity == "nbsp") out.push_back(' ');
        else if (!entity.empty() && entity[0] == '#') {
            char *end = nullptr;
            const int base = entity.size() > 2 && (entity[1] == 'x' || entity[1] == 'X') ? 16 : 10;
            const char *digits = entity.c_str() + (base == 16 ? 2 : 1);
            const uint32_t cp = static_cast<uint32_t>(std::strtoul(digits, &end, base));
            if (end && *end == '\0' && cp && cp <= 0x10ffff) append_utf8(cp, &out);
        } else out.append(text, i, semi - i + 1);
        i = semi + 1;
    }
    return out;
}

std::string plain_text(const std::string &xml)
{
    std::string out;
    bool in_tag = false;
    bool space = false;
    for (unsigned char c : xml) {
        if (c == '<') { in_tag = true; continue; }
        if (c == '>') { in_tag = false; space = true; continue; }
        if (in_tag) continue;
        if (std::isspace(c)) space = !out.empty();
        else {
            if (space && !out.empty()) out.push_back(' ');
            out.push_back(static_cast<char>(c));
            space = false;
        }
    }
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
    return decode_entities(out);
}

std::string extension_for(const std::string &id, const std::string &media_type)
{
    const std::string type = lower_ascii(media_type);
    if (type.find("jpeg") != std::string::npos || type.find("jpg") != std::string::npos) return ".jpg";
    if (type.find("png") != std::string::npos) return ".png";
    if (type.find("bmp") != std::string::npos) return ".bmp";
    if (type.find("gif") != std::string::npos) return ".gif";
    const size_t dot = id.find_last_of('.');
    if (dot != std::string::npos && id.size() - dot <= 6) return lower_ascii(id.substr(dot));
    return ".img";
}

int base64_value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

} // namespace

namespace {

// .fb2 files extracted from ZIP containers live in fb2_cache_dir() as an LRU
// cache (least recently opened is evicted first, by file mtime). The limit is
// twice MAX_FB2_BYTES, so the largest supported book always fits and the
// previous book usually stays cached too.
constexpr uint64_t ZIP_CACHE_LIMIT_BYTES = 2 * MAX_FB2_BYTES;
constexpr const char *ZIP_CACHE_PREFIX = "zip-";
constexpr const char *ZIP_CACHE_SUFFIX = ".fb2";
constexpr const char *ZIP_PART_SUFFIX = ".part";

bool has_suffix(const std::string &value, const char *suffix)
{
    const size_t length = std::strlen(suffix);
    return value.size() >= length && value.compare(value.size() - length, length, suffix) == 0;
}

bool has_zip_magic(const char *path)
{
    FILE *file = std::fopen(path, "rb");
    if (!file) return false;
    unsigned char magic[4] = {};
    const bool read = std::fread(magic, 1, sizeof(magic), file) == sizeof(magic);
    std::fclose(file);
    return read && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4;
}

bool hidden_zip_entry(const std::string &name)
{
    for (size_t pos = 0; pos < name.size();) {
        const size_t end = name.find('/', pos);
        const std::string part = name.substr(pos, end == std::string::npos ? end : end - pos);
        if (part.empty() || part[0] == '.' || part == "__MACOSX") return true;
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return false;
}

// The "first" .fb2 entry: the lexicographically smallest visible one, so the
// choice is stable even for multi-book archives.
bool first_fb2_entry(const EpubZip &zip, std::string *out)
{
    bool found = false;
    for (const auto &name : zip.entry_names()) {
        if (hidden_zip_entry(name) || !has_suffix(lower_ascii(name), ".fb2")) continue;
        if (!found || name < *out) *out = name;
        found = true;
    }
    return found;
}

uint64_t fnv1a64(const std::string &value)
{
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : value) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

struct CacheFile {
    std::string path;
    uint64_t size = 0;
    time_t mtime = 0;
};

// Lists complete cache entries. Leftovers of interrupted extractions (.part)
// are deleted on the way.
std::vector<CacheFile> list_zip_cache(const std::string &dir)
{
    std::vector<CacheFile> files;
    std::vector<std::string> stale;
    DIR *handle = opendir(dir.c_str());
    if (!handle) return files;
    while (const dirent *entry = readdir(handle)) {
        const std::string name = entry->d_name;
        if (name.rfind(ZIP_CACHE_PREFIX, 0) != 0) continue;
        const bool part = has_suffix(name, ZIP_PART_SUFFIX);
        if (!part && !has_suffix(name, ZIP_CACHE_SUFFIX)) continue;
        CacheFile file;
        file.path = dir + "/" + name;
        struct stat info = {};
        if (stat(file.path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
        if (part) {
            stale.push_back(file.path);
            continue;
        }
        file.size = static_cast<uint64_t>(info.st_size);
        file.mtime = info.st_mtime;
        files.push_back(std::move(file));
    }
    closedir(handle);
    for (const auto &path : stale) std::remove(path.c_str());
    return files;
}

// Do not evict good books on a corrupt archive or an unrelated I/O failure.
bool evict_oldest(std::vector<CacheFile> &files, uint64_t needed)
{
    if (!needed) return true;
    uint64_t reclaimable = 0;
    for (const auto &file : files) reclaimable += file.size;
    if (reclaimable < needed) return false;
    std::sort(files.begin(), files.end(), [](const CacheFile &a, const CacheFile &b) {
        return a.mtime != b.mtime ? a.mtime < b.mtime : a.path < b.path;
    });
    for (auto &file : files) {
        if (!file.size || std::remove(file.path.c_str()) != 0) continue;
        const uint64_t removed = file.size;
        file.size = 0;
        if (removed >= needed) return true;
        needed -= removed;
    }
    return false;
}

struct ZipCloser {
    EpubZip &zip;
    ~ZipCloser() { zip.close(); }
};

// Maps `path` to a file Fb2Book can parse directly. Plain files are returned
// unchanged; ZIP containers are extracted (or found) in the LRU cache.
bool resolve_fb2_source(const char *path, std::string *resolved, std::string *error)
{
    *resolved = path;
    if (!has_zip_magic(path)) return true;

    struct stat source = {};
    if (stat(path, &source) != 0 || source.st_size <= 0) {
        *error = "Could not open FB2 ZIP";
        return false;
    }
    // Source size and mtime are part of the name, so a replaced archive never
    // hits a stale entry; the old one just ages out of the LRU.
    const std::string dir = app_paths::fb2_cache_dir();
    char name[64];
    std::snprintf(name, sizeof(name), "%s%016llx-%08x-%08x%s", ZIP_CACHE_PREFIX,
                  static_cast<unsigned long long>(fnv1a64(path)),
                  static_cast<unsigned>(source.st_size), static_cast<unsigned>(source.st_mtime),
                  ZIP_CACHE_SUFFIX);
    const std::string target = dir + "/" + name;

    struct stat cached = {};
    if (stat(target.c_str(), &cached) == 0 && S_ISREG(cached.st_mode) && cached.st_size > 0) {
        struct utimbuf times = {std::time(nullptr), std::time(nullptr)};
        utime(target.c_str(), &times);  // mark as most recently used
        *resolved = target;
        ESP_LOGI(TAG, "FB2 ZIP cache hit: %s", target.c_str());
        return true;
    }

    if (cached.st_size == 0 && S_ISREG(cached.st_mode)) std::remove(target.c_str());
    EpubZip zip;
    if (!zip.open(path)) {
        *error = "Could not open FB2 ZIP (ZIP64 is unsupported)";
        return false;
    }
    ZipCloser closer{zip};
    std::string entry_name;
    if (!first_fb2_entry(zip, &entry_name)) {
        *error = "ZIP archive contains no .fb2 file";
        return false;
    }
    EpubZip::Entry entry;
    if (!zip.entry_info(entry_name, &entry)) {
        *error = "Could not read FB2 ZIP entry";
        return false;
    }
    if (entry.flags & 1) {
        *error = "Encrypted FB2 ZIP is not supported";
        return false;
    }
    if (entry.method != 0 && entry.method != 8) {
        *error = "FB2 ZIP uses an unsupported compression method";
        return false;
    }
    if (!entry.uncompressed_size || entry.uncompressed_size > MAX_FB2_BYTES) {
        *error = "FB2 inside ZIP is empty or too large";
        return false;
    }

    app_paths::ensure_dir(dir.c_str());
    const std::string part = target + ZIP_PART_SUFFIX;
    auto files = list_zip_cache(dir);
    uint64_t capacity = 0, available = 0;
    const uint64_t incoming = entry.uncompressed_size;
    if (esp_vfs_fat_info("/sdcard", &capacity, &available) == ESP_OK &&
        available < incoming && !evict_oldest(files, incoming - available)) {
        *error = "Not enough space for FB2 on SD card";
        return false;
    }
    struct stat done = {};
    if (!zip.extract_entry_to_file(entry_name, part, static_cast<uint32_t>(MAX_FB2_BYTES)) ||
        stat(part.c_str(), &done) != 0 || static_cast<uint64_t>(done.st_size) != incoming ||
        std::rename(part.c_str(), target.c_str()) != 0) {
        std::remove(part.c_str());
        *error = "Could not extract FB2 from ZIP";
        return false;
    }
    // The new file is not in this snapshot, even if the RTC was reset.
    uint64_t total = incoming;
    for (const auto &file : files) total += file.size;
    if (total > ZIP_CACHE_LIMIT_BYTES && !evict_oldest(files, total - ZIP_CACHE_LIMIT_BYTES)) {
        ESP_LOGW(TAG, "Could not trim FB2 ZIP cache");
    }
    ESP_LOGI(TAG, "FB2 ZIP extracted: %s -> %s (%u bytes)", entry_name.c_str(), target.c_str(),
             static_cast<unsigned>(entry.uncompressed_size));
    *resolved = target;
    return true;
}

} // namespace

bool Fb2Book::archive_contains_fb2(const char *path)
{
    if (!path || !path[0] || !has_zip_magic(path)) return false;
    EpubZip zip;
    if (!zip.open(path)) return false;
    ZipCloser closer{zip};
    std::string name;
    return first_fb2_entry(zip, &name);
}

bool Fb2Book::open(const char *path)
{
    close();
    if (!path || !path[0]) return false;
    std::string resolved, error;
    if (!resolve_fb2_source(path, &resolved, &error)) {
        _last_error = error;
        return false;
    }
    if (open_file(resolved.c_str())) return true;
    // Do not keep an unparsable extraction: it would fail the same way on
    // every reopen until it aged out of the cache.
    if (resolved != path) std::remove(resolved.c_str());
    return false;
}

bool Fb2Book::open_file(const char *path)
{
    metadata_memory::Budget budget;
    const int64_t open_started = esp_timer_get_time();
    close();
    if (!path || !path[0]) return false;
    struct stat info = {};
    if (stat(path, &info) != 0 || info.st_size <= 0 ||
        static_cast<uint64_t>(info.st_size) > MAX_FB2_BYTES) {
        _last_error = "FB2 file is empty or too large";
        return false;
    }
    auto fail = [&](const char *message) {
        close();
        _last_error = message;
        return false;
    };
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path, "rb"), &std::fclose);
    if (!file) return fail("Could not open FB2 file");
    constexpr size_t chunk = 32 * 1024;
#ifdef ESP_PLATFORM
    std::unique_ptr<char, decltype(&heap_caps_free)> buffer(
        static_cast<char *>(heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), &heap_caps_free);
#else
    std::unique_ptr<char[]> buffer(new char[chunk]);
#endif
    if (!buffer) return fail("FB2 needs more free PSRAM to build its index");
    _path = path;

    // Keep offsets into the original file. Neither the body nor Base64 images
    // need to be materialized while indexing.
    bool root = false, cover = false, body = false, notes = false;
    std::string first, last, cover_id, capture, text;
    BinaryItem binary;
    size_t style_start = 0;
    int depth = 0, containers = 0;
    size_t primary = 0, note = 0;
    Fb2SectionItem part;
    size_t title_start = 0;
    size_t heading_count = 0;
    auto finish = [&](size_t end) {
        if (part.href.empty()) return true;
        part.end = end;
        if (part.title.empty()) part.title = "Section " + std::to_string(notes ? note : primary);
        if (!budget.add(_sections.size(), sizeof(part),
                        {part.id.size(), part.href.size(), part.title.size()})) return false;
        if (part.in_spine) _spine_indices.push_back(_sections.size());
        _sections.push_back(std::move(part));
        part = Fb2SectionItem{};
        return true;
    };
    auto begin = [&](size_t start, bool continuation) {
        part.start = start;
        part.in_spine = !notes;
        part.continuation = continuation;
        part.initial_depth = depth;
        part.href = std::string(notes ? "fb2/note-" : "fb2/section-") +
                    std::to_string(notes ? note++ : primary++) + ".xhtml";
        if (continuation) part.title = _sections.back().title;
    };

    auto on_tag = [&](const std::string &raw, size_t start, size_t end) {
        if (raw.empty() || raw.front() == '?' || raw.front() == '!') return true;
        const std::string name = tag_name(raw);
        const bool closing = raw.front() == '/';
        const bool empty = raw.back() == '/';
        if (!capture.empty()) {
            if (closing && name == capture) {
                const auto value = plain_text(text);
                if (name == "lang") language = value.substr(0, 32);
                else if (name == "book-title") title = value;
                else if (name == "first-name") first = value;
                else if (name == "last-name") last = value;
                else if (!notes && depth > 1) {
                    if (!value.empty()) {
                        if (!budget.add(heading_count++, sizeof(Fb2Heading), {value.size()})) return false;
                        part.children.push_back({value, title_start, depth - 1});
                    }
                } else part.title = value;
                capture.clear();
                text.clear();
            } else if (name == "p" && text.size() < 8192) text += ' ';
        } else if (!closing && !empty &&
                   ((!body && ((name == "lang" && language.empty()) ||
                               (name == "book-title" && title.empty()) ||
                               (name == "first-name" && first.empty()) ||
                               (name == "last-name" && last.empty()))) ||
                    (body && name == "title" && !part.href.empty() &&
                     (part.title.empty() || (!notes && depth > 1 && !containers))))) {
            title_start = start;
            capture = name;
        }
        if (name == "fictionbook") root = true;
        if (name == "body") {
            body = !closing && !empty;
            if (!body) return finish(start);
            const auto kind = lower_ascii(xml_attr(raw, "name"));
            notes = kind.find("note") != std::string::npos || kind.find("comment") != std::string::npos;
            depth = containers = 0;
            return true;
        }
        if (!body) {
            if (name == "coverpage") cover = !closing && !empty;
            if (cover && name == "image" && cover_id.empty()) {
                auto href = xml_attr(raw, "href");
                if (!href.empty() && href.front() == '#') cover_id = href.substr(1);
            }
            if (name == "stylesheet" && !_stylesheet_end) {
                if (!closing) style_start = end;
                else if (style_start && start - style_start <= 64 * 1024) {
                    _stylesheet_start = style_start;
                    _stylesheet_end = start;
                }
            }
            if (name == "binary" && !empty) {
                if (!closing) {
                    binary.id = xml_attr(raw, "id");
                    binary.media_type = xml_attr(raw, "content-type");
                    binary.start = end;
                } else if (!binary.id.empty()) {
                    binary.end = start;
                    binary.href = "fb2res/resource-" + std::to_string(_binaries.size()) +
                                  extension_for(binary.id, binary.media_type);
                    if (!budget.add(_binaries.size(), sizeof(binary) + 64,
                                    {binary.id.size(), binary.media_type.size(), binary.href.size()})) return false;
                    _binary_hrefs[binary.id] = binary.href;
                    _binaries.push_back(std::move(binary));
                    binary = BinaryItem{};
                }
            }
            return true;
        }

        if (closing) {
            if (name == "section") {
                if (depth && --depth == 0) return finish(end);
            } else if (containers) --containers;
            return true;
        }
        const bool section = name == "section" && !empty;
        if (section && !depth) {
            if (!finish(start)) return false;
            begin(start, false);
            part.id = xml_attr(raw, "id");
        } else if (!notes && !depth && !containers && part.href.empty() &&
                   (name == "p" || name == "image" || name == "poem" || name == "cite")) {
            begin(start, false);
            part.title = title.empty() ? "Book" : title;
        }
        // Cut only between complete blocks. A continuation remains in the
        // same TOC chapter and reopens the enclosing section wrappers.
        if (!notes && !part.href.empty() && !containers && start - part.start >= 96 * 1024 &&
            (section || name == "p" || name == "subtitle" || name == "image" ||
             name == "poem" || name == "cite" || name == "table")) {
            if (!finish(start)) return false;
            begin(start, true);
        }
        if (section) ++depth;
        else if (!empty) ++containers;
        if (!part.href.empty() && raw.find('=') != std::string::npos) {
            auto id = xml_attr(raw, "id");
            if (id.empty()) id = xml_attr(raw, "name");
            if (!id.empty()) {
                if (!budget.add(_anchor_hrefs.size(), 64, {id.size(), part.href.size()})) return false;
                _anchor_hrefs[id] = part.href;
            }
        }
        return true;
    };

    std::string raw;
    size_t tag_start = 0;
    bool in_tag = false;
    char quote = 0;
    const char *terminator = nullptr;
    char prev = 0, prev2 = 0;
    const size_t size = static_cast<size_t>(info.st_size);
    for (size_t base = 0; base < size; base += chunk) {
        const size_t n = std::min(chunk, size - base);
        char *data = buffer.get();
        if (std::fread(data, 1, n, file.get()) != n) return fail("Could not read FB2 file");
        if (!base && n >= 2 && (!std::memcmp(data, "\xff\xfe", 2) || !std::memcmp(data, "\xfe\xff", 2)))
            return fail("UTF-16 FB2 is not supported; convert it to UTF-8");
        for (size_t i = 0; i < n; ++i) {
            const char c = data[i];
            if (terminator) {
                if (c == '>' && prev2 == terminator[0] && prev == terminator[1]) terminator = nullptr;
                prev2 = prev;
                prev = c;
            } else if (!in_tag) {
                const char *lt = static_cast<const char *>(std::memchr(data + i, '<', n - i));
                const size_t stop = lt ? static_cast<size_t>(lt - data) : n;
                if (!capture.empty()) text.append(data + i, std::min(stop - i, 8192 - text.size()));
                if (!lt) break;
                i = stop;
                tag_start = base + i;
                raw.clear();
                in_tag = true;
            } else if (!quote && c == '>') {
                if (!on_tag(raw, tag_start, base + i + 1))
                    return fail("Book navigation exceeds metadata memory limit");
                in_tag = false;
            } else {
                if (raw.size() >= 8192) return fail("FB2 XML tag too long");
                raw += c;
                if (quote == c) quote = 0;
                else if (!quote && (c == '"' || c == '\'')) quote = c;
                if ((raw.size() == 3 && raw == "!--") || (raw.size() == 8 && raw == "![CDATA[")) {
                    terminator = raw.size() == 3 ? "--" : "]]";
                    prev = prev2 = 0;
                    in_tag = false;
                }
            }
        }
    }
    if (!root || body || in_tag || terminator) return fail("Not a FictionBook 2 document");
    author = first + ((!first.empty() && !last.empty()) ? " " : "") + last;
    const auto found = _binary_hrefs.find(cover_id);
    if (found != _binary_hrefs.end()) _cover_href = found->second;
    buffer.reset();

    if (title.empty()) {
        const char *slash = std::strrchr(path, '/');
        title = slash ? slash + 1 : path;
        const size_t dot = title.find_last_of('.');
        if (dot != std::string::npos) title.erase(dot);
    }
    if (_spine_indices.empty()) {
        close();
        _last_error = "FB2 document has no readable body";
        return false;
    }
    ESP_LOGI(TAG, "opened title=%s sections=%u notes=%u binaries=%u cover=%s time=%lld ms spiram_free=%u",
             title.c_str(), static_cast<unsigned>(_spine_indices.size()),
             static_cast<unsigned>(_sections.size() - _spine_indices.size()),
             static_cast<unsigned>(_binaries.size()), _cover_href.c_str(),
             (esp_timer_get_time() - open_started) / 1000,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    return true;
}

void Fb2Book::close()
{
    _path.clear();
    _cover_href.clear();
    _last_error.clear();
    _stylesheet_start = _stylesheet_end = 0;
    title.clear();
    language.clear();
    author.clear();
    metadata_memory::release(_sections);
    metadata_memory::release(_spine_indices);
    metadata_memory::release(_binaries);
    metadata_memory::release(_anchor_hrefs);
    metadata_memory::release(_binary_hrefs);
}

bool Fb2Book::read_range(uint64_t start, uint64_t end, std::string *out) const
{
    if (!out || start >= end) return false;
#ifdef ESP_PLATFORM
    const size_t bytes = static_cast<size_t>(end - start);
    if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < bytes + 1 ||
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < 3 * bytes + 512 * 1024) {
        ESP_LOGW(TAG, "insufficient PSRAM for FB2 range bytes=%u", static_cast<unsigned>(bytes));
        return false;
    }
#endif
    FILE *file = std::fopen(_path.c_str(), "rb");
    if (!file || std::fseek(file, static_cast<long>(start), SEEK_SET) != 0) {
        if (file) std::fclose(file);
        return false;
    }
    out->resize(static_cast<size_t>(end - start));
    const bool ok = std::fread(out->data(), 1, out->size(), file) == out->size();
    std::fclose(file);
    if (!ok) out->clear();
    return ok;
}

std::string Fb2Book::transform_section(const Fb2SectionItem &section,
                                       const std::string &xml) const
{
    std::string out = "<html>";
    std::string css;
    if (_stylesheet_end > _stylesheet_start && read_range(_stylesheet_start, _stylesheet_end, &css))
        out += "<head><style>" + css + "</style></head>";
    out += "<body>";
    out.reserve(out.size() + xml.size() + 128);
    int wrappers = section.initial_depth;
    int title_depth = 0;
    for (int i = 0; i < wrappers; ++i) out += "<div data-reader-element=\"section\">";
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t start = xml.find('<', pos);
        if (start == std::string::npos) { out.append(xml, pos, std::string::npos); break; }
        out.append(xml, pos, start - pos);
        if (xml.compare(start, 4, "<!--") == 0) {
            const size_t end = xml.find("-->", start + 4);
            pos = end == std::string::npos ? xml.size() : end + 3;
            continue;
        }
        const size_t end = xml.find('>', start + 1);
        if (end == std::string::npos) break;
        const std::string raw = xml.substr(start + 1, end - start - 1);
        const std::string name = tag_name(raw);
        const bool closing = !raw.empty() && raw[0] == '/';
        const bool self_closing = !raw.empty() && raw.back() == '/';
        auto simple = [&](const char *mapped) {
            out += closing ? "</" : "<";
            out += mapped;
            if (!closing && name == "title")
                out += " id=\"fb2-title-" + std::to_string(section.start + start) + "\"";
            if (!closing && name != mapped) out += " data-reader-element=\"" + name + "\"";
            out += self_closing && !closing ? "/>" : ">";
        };

        if (name == "image" && !closing) {
            std::string href = xml_attr(raw, "href");
            if (!href.empty() && href[0] == '#') href.erase(0, 1);
            const auto found = _binary_hrefs.find(href);
            if (found != _binary_hrefs.end()) out += "<img src=\"../" + found->second + "\"/>";
        } else if (name == "a") {
            if (closing) out += "</a>";
            else {
                std::string href = xml_attr(raw, "href");
                std::string type = xml_attr(raw, "type");
                if (!href.empty() && href[0] == '#') {
                    const auto target = _anchor_hrefs.find(href.substr(1));
                    if (target != _anchor_hrefs.end()) {
                        const size_t slash = target->second.find_last_of('/');
                        href = target->second.substr(slash == std::string::npos ? 0 : slash + 1) + href;
                    }
                }
                out += "<a";
                if (!href.empty()) out += " href=\"" + href + "\"";
                if (!type.empty()) out += " type=\"" + type + "\"";
                out += ">";
            }
        } else if (name == "style") {
            if (closing) out += "</span>";
            else {
                out += "<span data-reader-element=\"style\"";
                const std::string style = xml_attr(raw, "name");
                if (!style.empty() && std::all_of(style.begin(), style.end(), [](unsigned char ch) {
                    return std::isalnum(ch) || ch == '-' || ch == '_' || ch >= 128;
                })) out += " class=\"" + style + "\"";
                out += self_closing ? "/>" : ">";
            }
        } else if (name == "title") {
            simple("h2");
            if (closing) {
                if (title_depth > 0) --title_depth;
            } else if (!self_closing) {
                ++title_depth;
            }
        } else if (name == "subtitle") simple("h3");
        else if (name == "section") {
            if (closing) {
                if (wrappers > 0) { --wrappers; out += "</div>"; }
            } else {
                ++wrappers;
                out += "<div data-reader-element=\"section\"";
                const std::string id = xml_attr(raw, "id");
                if (!id.empty()) out += " id=\"" + id + "\"";
                out += ">";
            }
        } else if (name == "empty-line") out += "<br/>";
        else if (name == "v" || name == "text-author" || name == "date") simple("p");
        else if (name == "poem" || name == "cite" || name == "epigraph") simple("blockquote");
        else if (name == "stanza") simple("div");
        else if (name == "emphasis") simple("em");
        else if (name == "p") {
            if (title_depth > 0) {
                // A FB2 <title> is a sequence of <p> lines, not a heading per
                // line. Keep the paragraphs inside the single <h2> as hard
                // breaks so they stay one heading block and paginate together.
                if (closing || self_closing) out += "<br/>";
                else {
                    const std::string id = xml_attr(raw, "id");
                    if (!id.empty()) out += "<span id=\"" + id + "\"></span>";
                }
            } else if (closing) out += "</p>";
            else {
                out += "<p";
                const std::string id = xml_attr(raw, "id");
                if (!id.empty()) out += " id=\"" + id + "\"";
                out += ">";
            }
        } else if (name == "strong" || name == "sup" || name == "sub" ||
                 name == "code" || name == "strikethrough") simple(name == "strikethrough" ? "span" : name.c_str());
        pos = end + 1;
    }
    while (wrappers-- > 0) out += "</div>";
    out += "</body></html>";
    (void)section;
    return out;
}

bool Fb2Book::read_section_to_string(const std::string &href, std::string *out) const
{
    if (!out) return false;
    for (const auto &section : _sections) {
        if (section.href != href) continue;
        std::string xml;
        if (!read_range(section.start, section.end, &xml)) return false;
        *out = transform_section(section, xml);
        return true;
    }
    return false;
}

bool Fb2Book::extract_resource_to_file(const std::string &href, const std::string &out_path) const
{
    const BinaryItem *item = nullptr;
    for (const auto &candidate : _binaries) {
        if (candidate.href == href) { item = &candidate; break; }
    }
    if (!item) return false;
    FILE *input = std::fopen(_path.c_str(), "rb");
    FILE *output = input ? std::fopen(out_path.c_str(), "wb") : nullptr;
    if (!input || !output || std::fseek(input, static_cast<long>(item->start), SEEK_SET) != 0) {
        if (output) std::fclose(output);
        if (input) std::fclose(input);
        return false;
    }
    uint32_t accumulator = 0;
    int bits = 0;
    bool ok = true;
    uint64_t remaining = item->end - item->start;
    uint8_t buffer[2048];
    while (remaining && ok) {
        const size_t take = static_cast<size_t>(std::min<uint64_t>(remaining, sizeof(buffer)));
        const size_t count = std::fread(buffer, 1, take, input);
        if (count != take) { ok = false; break; }
        remaining -= count;
        for (size_t i = 0; i < count; ++i) {
            const unsigned char c = buffer[i];
            if (std::isspace(c)) continue;
            if (c == '=') { remaining = 0; break; }
            const int value = base64_value(c);
            if (value < 0) { ok = false; break; }
            accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                const uint8_t byte = static_cast<uint8_t>((accumulator >> bits) & 0xff);
                if (std::fwrite(&byte, 1, 1, output) != 1) { ok = false; break; }
            }
        }
    }
    if (std::fclose(output) != 0) ok = false;
    std::fclose(input);
    if (!ok) std::remove(out_path.c_str());
    return ok;
}

bool Fb2Book::decode_resource(const std::string &href,
                              std::vector<uint8_t> *out,
                              size_t max_bytes,
                              bool allow_prefix) const
{
    if (!out || max_bytes == 0) return false;
    out->clear();
    const BinaryItem *item = nullptr;
    for (const auto &candidate : _binaries) {
        if (candidate.href == href) { item = &candidate; break; }
    }
    if (!item) return false;

    FILE *input = std::fopen(_path.c_str(), "rb");
    if (!input || std::fseek(input, static_cast<long>(item->start), SEEK_SET) != 0) {
        if (input) std::fclose(input);
        return false;
    }

    out->reserve(std::min<size_t>(max_bytes, 128 * 1024));
    uint32_t accumulator = 0;
    int bits = 0;
    bool ok = true;
    bool complete = false;
    uint64_t remaining = item->end - item->start;
    uint8_t buffer[2048];
    while (remaining && ok && !complete) {
        const size_t take = static_cast<size_t>(std::min<uint64_t>(remaining, sizeof(buffer)));
        const size_t count = std::fread(buffer, 1, take, input);
        if (count != take) { ok = false; break; }
        remaining -= count;
        for (size_t i = 0; i < count; ++i) {
            const unsigned char c = buffer[i];
            if (std::isspace(c)) continue;
            if (c == '=') { complete = true; break; }
            const int value = base64_value(c);
            if (value < 0) { ok = false; break; }
            accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                if (out->size() >= max_bytes) {
                    complete = allow_prefix;
                    ok = allow_prefix;
                    break;
                }
                out->push_back(static_cast<uint8_t>((accumulator >> bits) & 0xff));
            }
        }
    }
    std::fclose(input);
    if (!allow_prefix && remaining != 0 && !complete) ok = false;
    if (!ok || out->empty()) out->clear();
    return ok && !out->empty();
}

bool Fb2Book::read_resource_prefix(const std::string &href,
                                   std::vector<uint8_t> *out,
                                   size_t max_bytes) const
{
    return decode_resource(href, out, max_bytes, true);
}

bool Fb2Book::read_resource_to_memory(const std::string &href,
                                      std::vector<uint8_t> *out,
                                      uint32_t max_size) const
{
    return decode_resource(href, out, max_size, false);
}
