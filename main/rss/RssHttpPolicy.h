#pragma once
#include <string>
#include <vector>

namespace rss_http {
constexpr unsigned max_redirects = 3;
inline bool redirect_status(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}
inline bool split_url(const std::string& url, std::string& origin, std::string& host) {
    const size_t start = url.compare(0, 8, "https://") == 0 ? 8 :
                         url.compare(0, 7, "http://") == 0 ? 7 : 0;
    if (!start || url.find_first_of("\r\n\t ") != std::string::npos) return false;
    const size_t end = url.find_first_of("/?#", start);
    origin = url.substr(0, end);
    const std::string authority = origin.substr(start);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;
    if (authority[0] == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos) return false;
        host = authority.substr(1, close - 1);
    } else {
        host = authority.substr(0, authority.find(':'));
    }
    return !host.empty();
}
inline bool lowercase_hex(const std::string& text, size_t offset, size_t count) {
    if (offset > text.size() || count > text.size() - offset) return false;
    for (size_t i = offset; i < offset + count; ++i) {
        const char c = text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}
inline bool mypaper_keyed_url(const std::string& url) {
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return false;
    const size_t path = url.find_first_of("/?#", scheme + 3);
    constexpr size_t prefix_length = 5;
    constexpr size_t key_length = 64;
    return path != std::string::npos && url.compare(path, prefix_length, "/rss/") == 0 &&
        lowercase_hex(url, path + prefix_length, key_length) &&
        url.compare(path + prefix_length + key_length, 1, "/") == 0;
}
inline std::string log_url(const std::string& url) {
    if (!mypaper_keyed_url(url)) return url;
    return url.substr(0, url.find('/', url.find("://") + 3)) + "/rss/[redacted]";
}
inline bool valid_cursor(const std::string& cursor) {
    const size_t dot = cursor.find('.');
    const size_t start = !cursor.empty() && cursor.front() == '-' ? 1 : 0;
    if (dot == std::string::npos || dot <= start || dot - start > 13 ||
        cursor.size() - dot != 33 || !lowercase_hex(cursor, dot + 1, 32)) return false;
    for (size_t i = start; i < dot; ++i) {
        if (cursor[i] < '0' || cursor[i] > '9') return false;
    }
    return true;
}
inline std::string with_query_parameter(const std::string& url, const std::string& key,
                                        const std::string& value) {
    const std::string base = url.substr(0, url.find('#'));
    const size_t query = base.find('?');
    std::string result = base.substr(0, query);
    char separator = '?';
    if (query != std::string::npos) {
        for (size_t start = query + 1; start < base.size();) {
            const size_t end = base.find('&', start);
            const std::string field = base.substr(start, end == std::string::npos ? end : end - start);
            if (!field.empty() && field.substr(0, field.find('=')) != key) {
                result += separator + field;
                separator = '&';
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    return result + separator + key + "=" + value;
}
// Resolve public-feed redirects without changing the HTTPS hostname/SNI to an
// IP address. Explicitly disallow TLS downgrade, invalid schemes and credentials.
inline bool redirect_target(const std::string& base, const std::string& location,
                            std::string& out) {
    if (location.empty() || location.size() > 2048 ||
        location.find_first_of("\r\n\t ") != std::string::npos) return false;
    std::string origin, host;
    if (!split_url(base, origin, host)) return false;
    if (location.compare(0, 2, "//") == 0) {
        out = base.substr(0, base.find(':') + 1) + location;
    } else if (location.compare(0, 7, "http://") == 0 ||
               location.compare(0, 8, "https://") == 0) {
        out = location;
    } else {
        // A colon in the first path segment denotes another URI scheme.
        if (location.find(':') < location.find_first_of("/?#")) return false;
        std::string path = base.substr(origin.size());
        path.erase(path.find_first_of("?#") == std::string::npos ? path.size() : path.find_first_of("?#"));
        if (path.empty()) path = "/";
        if (location[0] == '/') out = origin + location;
        else if (location[0] == '?') out = origin + path + location;
        else if (location[0] == '#') out = base.substr(0, base.find('#')) + location;
        else out = origin + path.substr(0, path.rfind('/') + 1) + location;
    }
    out.erase(out.find('#') == std::string::npos ? out.size() : out.find('#'));
    std::string target_origin;
    if (!split_url(out, target_origin, host)) return false;
    if (base.compare(0, 8, "https://") == 0 && out.compare(0, 8, "https://") != 0) return false;
    // Normalize dot segments in relative Location paths.
    const size_t query = out.find('?', target_origin.size());
    const std::string suffix = query == std::string::npos ? "" : out.substr(query);
    const std::string path = out.substr(target_origin.size(), query == std::string::npos
        ? std::string::npos : query - target_origin.size());
    std::vector<std::string> parts;
    for (size_t p = 0; p < path.size();) {
        const size_t end = path.find('/', p);
        const std::string part = path.substr(p, end == std::string::npos ? end : end - p);
        if (part == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!part.empty() && part != ".") parts.push_back(part);
        if (end == std::string::npos) break;
        p = end + 1;
    }
    out = target_origin + "/";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += '/';
        out += parts[i];
    }
    if (path.size() > 1 && path.back() == '/' && out.back() != '/') out += '/';
    out += suffix;
    return true;
}
} // namespace rss_http
