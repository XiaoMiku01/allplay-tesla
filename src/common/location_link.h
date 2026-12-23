#pragma once

#include "iap2/wireless_client.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace allplay {

// A single iAPChannel negotiated on the verified RTSP connection. The stream
// ends with that event connection, including an event-only reconnect.
class LocationLink final : private core::IByteStream {
public:
    using Generation = std::function<uint64_t()>;
    using Sender = std::function<bool(const std::vector<uint8_t>&, uint64_t)>;

    LocationLink(core::iap2::WirelessTriggerConfig config, Generation current, Sender send,
                 bool waitForPeer = false, int offerDelayMs = 0);
    ~LocationLink() override;
    void feed(const std::vector<uint8_t>& data);
    void tunnelConnected();
    void disconnect() { close(); }
    bool finished() const { return closed_.load(); }

private:
    int read(uint8_t* buf, size_t size, int timeoutMs) override;
    bool writeAll(const uint8_t* buf, size_t size) override;
    void close() override;

    Generation current_;
    Sender send_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<uint8_t> input_;
    bool connected_ = false;
    std::atomic<bool> closed_{false};
    uint64_t generation_ = 0;
    std::thread worker_;
};

} // namespace allplay
