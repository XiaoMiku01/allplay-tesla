#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace allplay {
class DlnaRenderer;

// All methods run on the DLNA worker. The caller owns the renderer and
// stops the listener on loss of the paired phone or hotspot address.
class DlnaHttp final {
public:
    DlnaHttp();
    ~DlnaHttp();
    DlnaHttp(const DlnaHttp&) = delete;
    DlnaHttp& operator=(const DlnaHttp&) = delete;

    bool start(const std::string& localIPv4, const std::string& pairedPhoneIPv4,
               const std::string& uuid, DlnaRenderer& renderer);
    void poll();
    void stop();
    uint16_t port() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace allplay
