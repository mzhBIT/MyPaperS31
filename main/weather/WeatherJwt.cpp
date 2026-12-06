#include "weather/Weather.h"

#include "weather/vendor/monocypher/monocypher-ed25519.h"
#include <algorithm>
#include <cstring>

namespace weather {
namespace {
constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view pem_begin = "-----BEGIN PRIVATE KEY-----";
constexpr std::string_view pem_end = "-----END PRIVATE KEY-----";
constexpr uint8_t pkcs8_prefix[] = {0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06,
                                    0x03, 0x2b, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20};

bool decode_private_key(std::string_view key, uint8_t (&seed)[32])
{
    // DER PKCS#8 PrivateKeyInfo: Ed25519 OID followed by exactly one 32-byte seed.
    if (key.size() != 64) return false;
    uint8_t der[48]{};
    size_t written = 0;
    unsigned value = 0, bits = 0;
    bool valid = true;
    for (const char c : key) {
        const auto digit = alphabet.find(c);
        if (digit == std::string_view::npos) { valid = false; break; }
        value = (value << 6) | unsigned(digit);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            der[written++] = uint8_t(value >> bits);
        }
    }
    valid = valid && written == sizeof(der) && std::memcmp(der, pkcs8_prefix, sizeof(pkcs8_prefix)) == 0;
    if (valid) std::memcpy(seed, der + sizeof(pkcs8_prefix), sizeof(seed));
    crypto_wipe(der, sizeof(der));
    return valid;
}

std::string base64url(std::string_view bytes)
{
    constexpr char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string result;
    result.reserve((bytes.size() * 4 + 2) / 3);
    unsigned value = 0, bits = 0;
    for (const unsigned char byte : bytes) {
        value = value << 8 | byte;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            result += digits[(value >> bits) & 63];
        }
    }
    if (bits) result += digits[(value << (6 - bits)) & 63];
    return result;
}
} // namespace

std::string normalize_private_key(std::string_view key)
{
    const auto first = key.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    key = key.substr(first, key.find_last_not_of(" \t\r\n") - first + 1);
    if (key.substr(0, pem_begin.size()) == pem_begin &&
        key.size() >= pem_begin.size() + pem_end.size() &&
        key.substr(key.size() - pem_end.size()) == pem_end) {
        key.remove_prefix(pem_begin.size());
        key.remove_suffix(pem_end.size());
    }
    std::string result;
    for (char c : key) if (c != ' ' && c != '\r' && c != '\n' && c != '\t') result += c;
    return result;
}

bool valid_private_key(std::string_view key)
{
    uint8_t seed[32]{};
    const bool valid = decode_private_key(key, seed);
    crypto_wipe(seed, sizeof(seed));
    return valid;
}

std::string make_jwt(const Config &config, int64_t now)
{
    if (!valid_id(config.key_id) || !valid_id(config.developer_id) || !valid_id(config.project_id) || now < 1704067200LL)
        return {};
    uint8_t seed[32]{};
    if (!decode_private_key(config.private_key, seed)) return {};
    const std::string header = "{\"alg\":\"EdDSA\",\"kid\":\"" + config.key_id + "\"}";
    const std::string claims = "{\"iss\":\"" + config.developer_id + "\",\"sub\":\"" + config.project_id +
        "\",\"iat\":" + std::to_string(now - 30) + ",\"exp\":" + std::to_string(now + 870) + "}";
    const std::string signed_data = base64url(header) + '.' + base64url(claims);
    uint8_t secret[64], public_key[32], signature[64];
    crypto_ed25519_key_pair(secret, public_key, seed);
    crypto_ed25519_sign(signature, secret, reinterpret_cast<const uint8_t *>(signed_data.data()), signed_data.size());
    crypto_wipe(seed, sizeof(seed));
    crypto_wipe(secret, sizeof(secret));
    return signed_data + '.' + base64url({reinterpret_cast<const char *>(signature), sizeof(signature)});
}
} // namespace weather
