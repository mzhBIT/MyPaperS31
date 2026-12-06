#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <esp_log.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>

namespace nt26 {

struct TcpHeader {
    uint32_t source = 0, destination = 0;
    uint16_t source_port = 0, destination_port = 0;
    uint8_t flags = 0;
};

inline bool parse_tcp_header(const uint8_t *frame, size_t len, TcpHeader &out)
{
    constexpr size_t ethernet = 14, ipv4_min = 20, tcp_min = 20;
    if (len < ethernet + ipv4_min + tcp_min || frame[12] != 0x08 || frame[13] != 0) return false;
    const auto *ip = frame + ethernet;
    const size_t ihl = size_t(ip[0] & 0x0f) * 4;
    const size_t ip_len = (size_t(ip[2]) << 8) | ip[3];
    if ((ip[0] >> 4) != 4 || ihl < ipv4_min || ip_len < ihl + tcp_min ||
        ip_len > len - ethernet || ip[9] != 6 || (ip[6] & 0x3f) || ip[7]) return false;

    const auto *tcp = ip + ihl;
    const size_t tcp_len = size_t(tcp[12] >> 4) * 4;
    if (tcp_len < tcp_min || tcp_len > ip_len - ihl) return false;
    std::memcpy(&out.source, ip + 12, sizeof(out.source));
    std::memcpy(&out.destination, ip + 16, sizeof(out.destination));
    out.source_port = (uint16_t(tcp[0]) << 8) | tcp[1];
    out.destination_port = (uint16_t(tcp[2]) << 8) | tcp[3];
    out.flags = tcp[13];
    return true;
}

// Counts control packets for one in-flight connect. The packet hooks run in
// task context and neither log nor retain frame contents.
class TcpHandshakeTrace {
public:
    explicit TcpHandshakeTrace(uint32_t peer) : _peer(peer)
    {
        if (!peer) return;
        portENTER_CRITICAL(&_lock);
        if (!_target.load(std::memory_order_relaxed)) {
            if (++_generation == 0) ++_generation;
            _ticket = _generation;
            _port = 0;
            _counts = Counts{};
            _target.store(peer, std::memory_order_relaxed);
        }
        portEXIT_CRITICAL(&_lock);
    }

    ~TcpHandshakeTrace()
    {
        if (!_ticket) return;
        portENTER_CRITICAL(&_lock);
        const Counts snapshot = _counts;
        const unsigned port = _port;
        _target.store(0, std::memory_order_relaxed);
        portEXIT_CRITICAL(&_lock);
        const esp_ip4_addr_t peer{_peer};
        ESP_LOGI("NT26_TCP", "peer=" IPSTR ":443 local_port=%u syn_tx=%u uart_ok=%u modem_ack=%u syn_ack_rx=%u rst_rx=%u",
                 IP2STR(&peer), port, snapshot.syn, snapshot.uart, snapshot.ack,
                 snapshot.syn_ack, snapshot.rst);
    }

    TcpHandshakeTrace(const TcpHandshakeTrace &) = delete;
    TcpHandshakeTrace &operator=(const TcpHandshakeTrace &) = delete;

    static uint32_t tx_begin(const uint8_t *frame, size_t len)
    {
        if (!_target.load(std::memory_order_relaxed)) return 0;
        TcpHeader tcp;
        if (!parse_tcp_header(frame, len, tcp) || tcp.destination_port != 443 ||
            (tcp.flags & (SYN | ACK | RST)) != SYN) return 0;
        uint32_t ticket = 0;
        portENTER_CRITICAL(&_lock);
        if (_target.load(std::memory_order_relaxed) == tcp.destination &&
            (!_port || _port == tcp.source_port)) {
            _port = tcp.source_port;
            ++_counts.syn;
            ticket = _generation;
        }
        portEXIT_CRITICAL(&_lock);
        return ticket;
    }

    static void tx_done(uint32_t ticket, bool sent, bool acked)
    {
        if (!ticket) return;
        portENTER_CRITICAL(&_lock);
        if (_target.load(std::memory_order_relaxed) && ticket == _generation) {
            _counts.uart += sent;
            _counts.ack += acked;
        }
        portEXIT_CRITICAL(&_lock);
    }

    static void rx(const uint8_t *frame, size_t len)
    {
        if (!_target.load(std::memory_order_relaxed)) return;
        TcpHeader tcp;
        if (!parse_tcp_header(frame, len, tcp) || tcp.source_port != 443 ||
            !(tcp.flags & (SYN | RST))) return;
        portENTER_CRITICAL(&_lock);
        if (_target.load(std::memory_order_relaxed) == tcp.source && tcp.destination_port == _port) {
            _counts.syn_ack += (tcp.flags & (SYN | ACK)) == (SYN | ACK);
            _counts.rst += (tcp.flags & RST) != 0;
        }
        portEXIT_CRITICAL(&_lock);
    }

private:
    enum : uint8_t { SYN = 0x02, RST = 0x04, ACK = 0x10 };
    struct Counts { unsigned syn, uart, ack, syn_ack, rst; };
    inline static portMUX_TYPE _lock = portMUX_INITIALIZER_UNLOCKED;
    inline static std::atomic<uint32_t> _target{0};
    inline static uint32_t _generation = 0;
    inline static uint16_t _port = 0;
    inline static Counts _counts{};
    uint32_t _peer;
    uint32_t _ticket = 0;
};

} // namespace nt26
