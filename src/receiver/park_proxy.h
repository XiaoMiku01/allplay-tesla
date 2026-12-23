#pragma once

#include <curl/curl.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct in_addr;
struct in6_addr;
namespace core { struct UdpPeer; }

namespace allplay {
bool parkPublicIp(const in_addr&);
bool parkPublicIp(const in6_addr&);
bool parkPublicUrl(const std::string& url);
uint16_t parkCdnPort(const std::string& url);

struct ParkResources;
// For a controller serving its own media. The initial URI pins one origin,
// and both IP addresses are supplied by the active CarPlay session.
struct ParkPhoneMedia {
    std::string origin, phone, local;
    uint16_t port;
    bool matches(const std::string& url) const;
};
std::shared_ptr<ParkResources> parkPhoneMedia(const std::string& url,
    const std::string& phoneIP, const std::string& localIP);

// The peer must come from the authenticated control connection. Its address
// and interface, never a DNS answer or a playlist, identify the phone.
class ParkProxy {
public:
    static std::shared_ptr<const ParkProxy> create(
        const core::UdpPeer& peer, const std::string& url, uint16_t port,
        const std::vector<uint8_t>& psk, const std::vector<uint8_t>& identity,
        const std::string& authorization);
    static bool isPhoneLocal(const std::string& url);

    ~ParkProxy();
    ParkProxy(const ParkProxy&) = delete;
    ParkProxy& operator=(const ParkProxy&) = delete;

private:
    friend class ParkProxyTunnel;
    struct Data;
    explicit ParkProxy(std::unique_ptr<Data>);
    std::unique_ptr<Data> data_;
};

// One request, including one HTTP CONNECT and one socketpair. Remove the
// easy handle from the multi handle before stop(), including on redirects.
class ParkProxyTunnel {
public:
    ParkProxyTunnel();
    ~ParkProxyTunnel();
    ParkProxyTunnel(const ParkProxyTunnel&) = delete;
    ParkProxyTunnel& operator=(const ParkProxyTunnel&) = delete;

    bool configure(CURL* easy, const std::shared_ptr<const ParkProxy>& proxy,
                   const std::string& url, std::function<bool()> cancelled);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace allplay
