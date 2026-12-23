/**
 * @file   udp.h
 * @brief  UDP socket abstraction (CarPlay audio uses RTP/RTCP over UDP)
 * @author blt
 */

// ============================================================================
// core/port/udp.h — UDP socket abstraction (CarPlay audio uses RTP/RTCP over UDP)
// ============================================================================
// Symmetric with ITcpListener: the protocol layer consumes only this interface; posix/Android each provide the backend.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <cstddef>

namespace core {

// The address comes only from the paired control connection, never from
// an incoming media datagram or an address supplied in a SETUP body.
struct UdpPeer {
    std::array<uint8_t, 16> address{}; // dual-stack IPv6, including mapped IPv4
    uint32_t scope = 0;
    bool valid = false;
};

/// A bound UDP socket (datagrams).
class IUdpSocket {
public:
    virtual ~IUdpSocket() = default;

    /// Bind a local port (port=0 lets the kernel choose; read it back with port()). Returns false and sets err on failure.
    virtual bool bind(uint16_t port, std::string* err) = 0;
    /// Receive one datagram. >0 = byte count; 0 = timeout; <0 = closed/error.
    virtual int recv(uint8_t* buf, size_t n, int timeoutMs) = 0;
    /// Send a datagram back to the source of the last recv (for NTP/RTCP responses).
    virtual bool send(const uint8_t* buf, size_t n) = 0;
    virtual bool sendTo(const UdpPeer&, uint16_t, const uint8_t*, size_t) { return false; }
    virtual uint16_t port() const = 0;
    virtual void close() = 0;
};

}  // namespace core
