#pragma once

#include "port/tcp.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

namespace allplay {

// One verified SETUP, one inbound type-130 connection. The outbound direction
// remains on the event channel. Callbacks run on the reader thread, so the
// session must destroy this object before releasing its iAP2 link.
class IapTunnel final {
public:
    using Notify = std::function<void()>;
    using Receive = std::function<void(const std::vector<uint8_t>&)>;

    IapTunnel(std::unique_ptr<core::ITcpListener> bound,
              const std::vector<uint8_t>& shared, uint64_t seed,
              const core::UdpPeer& peer, Notify onOpen, Receive onData, Notify onClose);
    ~IapTunnel();
    IapTunnel(const IapTunnel&) = delete;
    IapTunnel& operator=(const IapTunnel&) = delete;

    uint16_t port() const { return port_; }
    bool finished() const { return finished_.load(); }
    void stop();

private:
    const char* receive(core::ITcpStream& stream, const std::vector<uint8_t>& readKey,
                        const Receive& onData);
    const uint16_t port_;
    std::atomic<bool> stopping_{false}, finished_{false};
    unsigned frames_ = 0, comm_ = 0, ignored_ = 0;
    std::thread reader_;
};

} // namespace allplay
