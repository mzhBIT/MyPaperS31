#include "modem/SmsPdu.h"
#include "time/time_basis.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace sms_pdu {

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

bool next_utf8(const char *text, size_t length, size_t *offset, uint32_t *cp)
{
    if (*offset >= length) return false;
    const uint8_t c = static_cast<uint8_t>(text[(*offset)++]);
    if (c < 0x80) { *cp = c; return true; }
    int continuation = 0;
    uint32_t value = 0;
    if ((c & 0xe0) == 0xc0) { continuation = 1; value = c & 0x1f; }
    else if ((c & 0xf0) == 0xe0) { continuation = 2; value = c & 0x0f; }
    else if ((c & 0xf8) == 0xf0) { continuation = 3; value = c & 0x07; }
    else { *cp = 0xfffd; return true; }
    if (*offset + continuation > length) { *cp = 0xfffd; *offset = length; return true; }
    while (continuation--) {
        const uint8_t next = static_cast<uint8_t>(text[(*offset)++]);
        if ((next & 0xc0) != 0x80) { *cp = 0xfffd; return true; }
        value = (value << 6) | (next & 0x3f);
    }
    *cp = value;
    return true;
}

std::string utf8_to_ucs2_hex(const char *text, size_t *units_out)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    const size_t length = std::strlen(text);
    size_t offset = 0;
    size_t units = 0;
    while (offset < length) {
        uint32_t cp = 0;
        if (!next_utf8(text, length, &offset, &cp)) break;
        uint16_t words[2] = {};
        int word_count = 1;
        if (cp <= 0xffff && !(cp >= 0xd800 && cp <= 0xdfff)) words[0] = cp;
        else if (cp <= 0x10ffff) {
            cp -= 0x10000;
            words[0] = static_cast<uint16_t>(0xd800 | (cp >> 10));
            words[1] = static_cast<uint16_t>(0xdc00 | (cp & 0x3ff));
            word_count = 2;
        } else words[0] = 0xfffd;
        for (int i = 0; i < word_count; ++i) {
            const uint16_t word = words[i];
            result.push_back(hex[(word >> 12) & 0xf]);
            result.push_back(hex[(word >> 8) & 0xf]);
            result.push_back(hex[(word >> 4) & 0xf]);
            result.push_back(hex[word & 0xf]);
            ++units;
        }
    }
    if (units_out) *units_out = units;
    return result;
}

void append_hex_byte(std::string *output, uint8_t value)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    output->push_back(hex[value >> 4]);
    output->push_back(hex[value & 0x0f]);
}

bool make_ucs2_submit_pdu(const char *address_utf8, const char *text_utf8,
                          std::string *pdu, size_t *tpdu_bytes,
                          size_t *units_out)
{
    if (!address_utf8 || !text_utf8 || !pdu || !tpdu_bytes) return false;
    const bool international = address_utf8[0] == '+';
    std::string digits;
    for (const char *cursor = address_utf8; *cursor; ++cursor) {
        if (*cursor >= '0' && *cursor <= '9') digits.push_back(*cursor);
        else if (*cursor != '+' && *cursor != ' ' && *cursor != '-') return false;
    }
    if (digits.empty() || digits.size() > 20) return false;

    size_t units = 0;
    const std::string body = utf8_to_ucs2_hex(text_utf8, &units);
    if (units == 0 || units > 70 || body.size() / 2 > 140) return false;

    std::string result;
    result.reserve(32 + digits.size() + body.size());
    result += "00";  // Use the SIM/network default SMSC.
    result += "1100";  // SMS-SUBMIT, relative VP present, message reference 0.
    append_hex_byte(&result, static_cast<uint8_t>(digits.size()));
    append_hex_byte(&result, international ? 0x91 : 0x81);
    for (size_t i = 0; i < digits.size(); i += 2) {
        result.push_back(i + 1 < digits.size() ? digits[i + 1] : 'F');
        result.push_back(digits[i]);
    }
    result += "0008AA";  // PID=0, DCS=UCS2, relative validity period.
    append_hex_byte(&result, static_cast<uint8_t>(body.size() / 2));
    result += body;
    *tpdu_bytes = result.size() / 2 - 1;  // CMGS excludes SMSC length octet.
    if (units_out) *units_out = units;
    *pdu = std::move(result);
    return true;
}

int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool hex_bytes(const std::string &value, std::vector<uint8_t> *bytes)
{
    if (value.empty() || value.size() % 2) return false;
    bytes->clear();
    bytes->reserve(value.size() / 2);
    for (size_t i = 0; i < value.size(); i += 2) {
        const int high = hex_value(value[i]);
        const int low = hex_value(value[i + 1]);
        if (high < 0 || low < 0) return false;
        bytes->push_back(static_cast<uint8_t>((high << 4) | low));
    }
    return true;
}

std::string decode_ucs2(const uint8_t *data, size_t size)
{
    std::string output;
    for (size_t i = 0; i + 1 < size; i += 2) {
        uint16_t word = static_cast<uint16_t>((data[i] << 8) | data[i + 1]);
        uint32_t cp = word;
        if (word >= 0xd800 && word <= 0xdbff && i + 3 < size) {
            uint16_t low = static_cast<uint16_t>((data[i + 2] << 8) | data[i + 3]);
            if (low >= 0xdc00 && low <= 0xdfff) {
                cp = 0x10000 + ((word - 0xd800) << 10) + (low - 0xdc00);
                i += 2;
            }
        }
        if (cp >= 0xd800 && cp <= 0xdfff) cp = 0xfffd;
        append_utf8(&output, cp);
    }
    return output;
}

// 3GPP TS 23.038 default alphabet, indexed by septet value.
constexpr uint16_t GSM7[] = {
    '@', 0x00a3, '$', 0x00a5, 0x00e8, 0x00e9, 0x00f9, 0x00ec,
    0x00f2, 0x00c7, '\n', 0x00d8, 0x00f8, '\r', 0x00c5, 0x00e5,
    0x0394, '_', 0x03a6, 0x0393, 0x039b, 0x03a9, 0x03a0, 0x03a8,
    0x03a3, 0x0398, 0x039e, 0, 0x00c6, 0x00e6, 0x00df, 0x00c9,
    ' ', '!', '"', '#', 0x00a4, '%', '&', '\'',
    '(', ')', '*', '+', ',', '-', '.', '/',
    '0', '1', '2', '3', '4', '5', '6', '7',
    '8', '9', ':', ';', '<', '=', '>', '?',
    0x00a1, 'A', 'B', 'C', 'D', 'E', 'F', 'G',
    'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',
    'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W',
    'X', 'Y', 'Z', 0x00c4, 0x00d6, 0x00d1, 0x00dc, 0x00a7,
    0x00bf, 'a', 'b', 'c', 'd', 'e', 'f', 'g',
    'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o',
    'p', 'q', 'r', 's', 't', 'u', 'v', 'w',
    'x', 'y', 'z', 0x00e4, 0x00f6, 0x00f1, 0x00fc, 0x00e0,
};

uint32_t gsm7_extension(uint8_t code)
{
    switch (code) {
    case 0x0a: return '\f';
    case 0x14: return '^';
    case 0x28: return '{';
    case 0x29: return '}';
    case 0x2f: return '\\';
    case 0x3c: return '[';
    case 0x3d: return '~';
    case 0x3e: return ']';
    case 0x40: return '|';
    case 0x65: return 0x20ac;
    default: return ' ';
    }
}

std::string decode_gsm7(const uint8_t *data, size_t size, size_t septets,
                        size_t skip_septets = 0)
{
    std::string result;
    bool escaped = false;
    for (size_t i = skip_septets; i < septets; ++i) {
        const size_t bit = i * 7;
        if (bit + 7 > size * 8) break;
        const uint8_t code = static_cast<uint8_t>(
            ((static_cast<unsigned>(data[bit / 8]) >> (bit % 8)) |
             (bit / 8 + 1 < size ? static_cast<unsigned>(data[bit / 8 + 1]) <<
                                          (8 - bit % 8) : 0)) & 0x7f);
        if (escaped) {
            append_utf8(&result, gsm7_extension(code));
            escaped = false;
        } else if (code == 0x1b) {
            escaped = true;
        } else {
            append_utf8(&result, GSM7[code]);
        }
    }
    return result;
}

void copy_field(char *target, size_t capacity, const std::string &value)
{
    if (!target || capacity == 0) return;
    std::snprintf(target, capacity, "%s", value.c_str());
}

bool normalize_sms_time(const std::string &value, char *display,
                        size_t capacity, int64_t *sort_key)
{
    int64_t utc_seconds = 0;
    return time_basis_parse_modem(value.c_str(), &utc_seconds) &&
           time_basis_format_utc(utc_seconds, display, capacity, sort_key);
}

int swapped_bcd(uint8_t value)
{
    const int low = value & 0x0f;
    const int high = value >> 4;
    return low <= 9 && high <= 9 ? low * 10 + high : -1;
}

bool pdu_address(const std::vector<uint8_t> &pdu, size_t *cursor,
                 std::string *address)
{
    if (*cursor + 2 > pdu.size()) return false;
    const size_t digits = pdu[(*cursor)++];
    const uint8_t type = pdu[(*cursor)++];
    const bool alpha = (type & 0x70) == 0x50;
    // TP-OA length is in useful semi-octets even for alphanumeric IDs.
    const size_t octets = (digits + 1) / 2;
    if (*cursor + octets > pdu.size()) return false;
    if (alpha) {
        *address = decode_gsm7(pdu.data() + *cursor, octets, digits * 4 / 7);
    } else {
        address->clear();
        if ((type & 0x70) == 0x10) address->push_back('+');
        for (size_t i = 0; i < digits; ++i) {
            const uint8_t nibble = i % 2 ? pdu[*cursor + i / 2] >> 4 :
                                          pdu[*cursor + i / 2] & 0x0f;
            static constexpr char dial[] = "0123456789*#abc";
            if (nibble >= sizeof(dial) - 1) return false;
            address->push_back(dial[nibble]);
        }
    }
    *cursor += octets;
    return true;
}

bool pdu_timestamp(const uint8_t *scts, ml307_sms_message_t *item)
{
    const int yy = swapped_bcd(scts[0]);
    const int month = swapped_bcd(scts[1]);
    const int day = swapped_bcd(scts[2]);
    const int hour = swapped_bcd(scts[3]);
    const int minute = swapped_bcd(scts[4]);
    const int second = swapped_bcd(scts[5]);
    const uint8_t zone = scts[6];
    const int quarters = (zone & 0x07) * 10 + (zone >> 4);
    if (yy < 0 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second > 59 || quarters > 96) return false;
    char raw[32];
    std::snprintf(raw, sizeof(raw), "%02d/%02d/%02d,%02d:%02d:%02d%c%02d",
                  yy, month, day, hour, minute, second,
                  zone & 0x08 ? '-' : '+', quarters);
    return normalize_sms_time(raw, item->timestamp, sizeof(item->timestamp),
                              &item->sort_key);
}

bool parse_pdu(const std::string &hex, ml307_sms_message_t *item)
{
    std::vector<uint8_t> pdu;
    if (!hex_bytes(hex, &pdu) || pdu.empty()) return false;
    size_t cursor = 0;
    const size_t smsc_octets = pdu[cursor++];
    if (cursor + smsc_octets >= pdu.size()) return false;
    cursor += smsc_octets;
    const uint8_t first = pdu[cursor++];
    const uint8_t mti = first & 0x03;
    if (mti != 0 && mti != 1) return false;
    item->outgoing = mti == 1;
    if (item->outgoing) {
        if (cursor >= pdu.size()) return false;
        ++cursor; // TP-MR
    }
    std::string address;
    if (!pdu_address(pdu, &cursor, &address) || cursor + 2 > pdu.size()) return false;
    copy_field(item->address, sizeof(item->address), address);
    ++cursor; // TP-PID
    const uint8_t dcs = pdu[cursor++];
    if (!item->outgoing) {
        if (cursor + 7 > pdu.size()) return false;
        if (!pdu_timestamp(pdu.data() + cursor, item)) {
            copy_field(item->timestamp, sizeof(item->timestamp), "Time unknown");
        }
        cursor += 7;
    } else {
        const uint8_t vpf = (first >> 3) & 0x03;
        const size_t vp_octets = vpf == 2 ? 1 : (vpf == 1 || vpf == 3 ? 7 : 0);
        if (cursor + vp_octets > pdu.size()) return false;
        cursor += vp_octets;
        copy_field(item->timestamp, sizeof(item->timestamp), "Time unknown");
    }
    if (cursor >= pdu.size()) return false;
    const size_t udl = pdu[cursor++];
    const uint8_t *ud = pdu.data() + cursor;
    const size_t available = pdu.size() - cursor;
    const bool has_header = (first & 0x40) != 0;
    const size_t header_octets = has_header && available ? static_cast<size_t>(ud[0]) + 1 : 0;
    if (header_octets > available) return false;
    std::string body;
    // DCS general coding and message-class groups; 0xF* also uses GSM-7/8-bit.
    const bool general = (dcs & 0xc0) == 0;
    const bool class_group = (dcs & 0xf0) == 0xf0;
    const int alphabet = general && (dcs & 0x20) ? 3 :
                         general ? ((dcs >> 2) & 0x03) :
                         class_group ? ((dcs & 0x04) ? 1 : 0) :
                         (dcs & 0xf0) == 0xe0 ? 2 :
                         (dcs & 0xf0) == 0xc0 || (dcs & 0xf0) == 0xd0 ? 0 : 3;
    if (alphabet == 0) {
        const size_t octets = (udl * 7 + 7) / 8;
        if (octets > available) return false;
        const size_t skip = (header_octets * 8 + 6) / 7;
        body = decode_gsm7(ud, octets, udl, skip);
    } else if (alphabet == 2) {
        if (header_octets > udl || udl > available) return false;
        body = decode_ucs2(ud + header_octets, udl - header_octets);
    } else if (alphabet == 1) {
        if (header_octets > udl || udl > available) return false;
        bool printable = true;
        for (size_t i = header_octets; i < udl; ++i) {
            if ((ud[i] < 0x20 && ud[i] != '\n' && ud[i] != '\r' && ud[i] != '\t') ||
                ud[i] > 0x7e) {
                printable = false;
                break;
            }
        }
        body = printable ? std::string(reinterpret_cast<const char *>(ud + header_octets),
                                       udl - header_octets) : "[Binary SMS]";
    } else {
        body = "[Unsupported SMS encoding]";
    }
    copy_field(item->text, sizeof(item->text), body);
    return true;
}

void parse_list(const std::string &response, ml307_sms_message_t *messages,
                size_t capacity, size_t *count, const char *prefix, bool retain_newest)
{
    *count = 0;
    size_t cursor = 0;
    int pending_index = -1;
    int pending_status = -1;
    while (cursor <= response.size()) {
        size_t end = response.find('\n', cursor);
        if (end == std::string::npos) end = response.size();
        std::string line = response.substr(cursor, end - cursor);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        cursor = end + 1;
        if (line.rfind(prefix, 0) == 0) {
            if (std::strcmp(prefix, "+CMGL:") == 0) {
                if (std::sscanf(line.c_str(), "+CMGL: %d,%d", &pending_index,
                                &pending_status) != 2) pending_index = -1;
            } else {
                pending_index = 0;
                if (std::sscanf(line.c_str(), "+CMGR: %d", &pending_status) != 1) {
                    pending_index = -1;
                }
            }
        } else if (pending_index >= 0 && capacity && (*count < capacity || retain_newest)) {
            ml307_sms_message_t item = {};
            item.index = pending_index;
            item.unread = pending_status == 0;
            if (parse_pdu(line, &item)) {
                if (!item.sort_key) item.sort_key = pending_index;
                if (*count < capacity) {
                    messages[(*count)++] = item;
                } else {
                    const auto oldest = std::min_element(messages, messages + *count,
                        [](const auto &a, const auto &b) { return a.sort_key < b.sort_key; });
                    if (item.sort_key >= oldest->sort_key) *oldest = item;
                }
                pending_index = -1;
            }
        }
    }
}

} // namespace sms_pdu
