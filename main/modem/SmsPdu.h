#pragma once

#include "modem/ml307_sms.h"
#include <string>

namespace sms_pdu {
std::string utf8_to_ucs2_hex(const char *text, size_t *units_out = nullptr);
bool make_ucs2_submit_pdu(const char *address, const char *text,
                          std::string *pdu, size_t *tpdu_bytes, size_t *units_out);
bool parse_pdu(const std::string &hex, ml307_sms_message_t *message);
void parse_list(const std::string &response, ml307_sms_message_t *messages,
                size_t capacity, size_t *count, const char *prefix, bool retain_newest = false);
}
