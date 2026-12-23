#include "location_link.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace allplay {
using namespace std::chrono_literals;

LocationLink::LocationLink(core::iap2::WirelessTriggerConfig config, Generation current, Sender send,
                           bool waitForPeer, int offerDelayMs)
    : current_(std::move(current)), send_(std::move(send))
{
    worker_ = std::thread([this, waitForPeer, offerDelayMs, cfg = std::move(config)]() mutable {
        using Clock = std::chrono::steady_clock;
        const bool tunnel = cfg.projectionTunnel;
        const char* path = tunnel ? "type130" : "event";
        const auto deadline = Clock::now() + 15s;
        // RECORD, the event socket and the incoming data stream can arrive
        // in any order. Never carry queued data over to a different event socket.
        auto offerAt = Clock::time_point::max();
        while (!closed_) {
            const auto generation = current_();
            if (generation_ && generation_ != generation) {
                close();
                return;
            }
            if (!generation_ && generation) {
                generation_ = generation;
                offerAt = Clock::now() + std::chrono::milliseconds(offerDelayMs);
            }
            std::unique_lock<std::mutex> lk(mutex_);
            const bool ready = tunnel ? connected_
                                      : (input_.size() >= 6 || (!waitForPeer && Clock::now() >= offerAt));
            if (generation_ && ready) break;
            if (tunnel && Clock::now() >= deadline) {
                closed_ = true;
                std::fprintf(stderr, "[iAP2] link=projection start_timeout event=%d connected=%d\n",
                             int(generation_ != 0), int(connected_));
                return;
            }
            changed_.wait_for(lk, 50ms);
        }
        if (closed_ || generation_ != current_()) { close(); return; }
        std::fprintf(stderr, "[iAP2] link=projection transport=%s start\n", path);
        cfg.cancel = &closed_;
        // Check the session again immediately before requesting any sensor data.
        auto guard = [this](auto& source) {
            if (!source) return;
            source = [this, read = std::move(source)](auto& value) {
                return !closed_ && current_() == generation_ && read(value);
            };
        };
        guard(cfg.locationFix);
        guard(cfg.vehicleStatus);
        guard(cfg.projectionServices.motion);
        const auto resetMotion = cfg.projectionServices.resetMotion;
        if (resetMotion) cfg.projectionServices.resetMotion = [this, resetMotion] {
            if (!closed_ && current_() == generation_) resetMotion();
        };
        auto onCall = cfg.projectionServices.phone;
        if (onCall) cfg.projectionServices.phone = [this, onCall](PhoneState state) {
            if (!closed_ && current_() == generation_) onCall(state);
        };
        core::iap2::WirelessTrigger client(this, std::move(cfg));
        client.run();
        if (resetMotion && current_() == generation_) resetMotion();
        if (onCall && current_() == generation_) onCall(PhoneState::None);
        const auto& error = client.error();
        const char* reason = closed_ ? "stop" : current_() != generation_ ? "event_changed" :
            error.find("timed out") != std::string::npos ? "timeout" :
            error.find("Identification rejected") != std::string::npos ? "identification_rejected" :
            error.find("AuthenticationFailed") != std::string::npos ? "authentication_failed" :
            error.find("write failed") != std::string::npos ? "send_failed" :
            error.find("Link declared dead") != std::string::npos ? "link_dead" : "disconnected";
        std::fprintf(stderr, "[iAP2] link=projection transport=%s end=%s stage=%d\n",
                     path, reason, int(client.stage()));
        close();
    });
}

void LocationLink::tunnelConnected()
{
    {
        std::lock_guard<std::mutex> lk(mutex_);
        connected_ = true;
    }
    changed_.notify_all();
}

LocationLink::~LocationLink()
{
    close();
    worker_.join();
}

void LocationLink::close()
{
    {
        std::lock_guard<std::mutex> lk(mutex_);
        closed_ = true;
    }
    changed_.notify_all();
}

// Also called with the event channel lock held. Never call back into the
// channel while holding mutex_, and never wait here for the worker.
void LocationLink::feed(const std::vector<uint8_t>& data)
{
    if (closed_ || data.empty()) return;
    std::lock_guard<std::mutex> lk(mutex_);
    constexpr size_t limit = 128 * 1024;
    if (data.size() > limit - input_.size()) {
        std::fputs("[iAP2] link=projection input_overflow\n", stderr);
        closed_ = true;
        changed_.notify_all();
        return;
    }
    input_.insert(input_.end(), data.begin(), data.end());
    changed_.notify_one();
}

int LocationLink::read(uint8_t* buf, size_t size, int timeoutMs)
{
    if (current_() != generation_) return -1;
    std::unique_lock<std::mutex> lk(mutex_);
    changed_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                      [this] { return closed_ || !input_.empty(); });
    if (closed_) return -1;
    const auto count = std::min(size, input_.size());
    std::copy_n(input_.begin(), count, buf);
    input_.erase(input_.begin(), input_.begin() + count);
    return int(count);
}

bool LocationLink::writeAll(const uint8_t* buf, size_t size)
{
    // LinkEngine aggregates output like a serial stream. iAPSendMessage wraps
    // each DETECT marker or complete FF 5A link packet in its own plist.
    while (!closed_ && size) {
        if (current_() != generation_) return false;
        if (size < 6 || buf[0] != 0xff) return false;
        const size_t n = buf[1] == 0x55 ? 6 : (size_t(buf[2]) << 8) | buf[3];
        if (n < 6 || n > size || !send_({buf, buf + n}, generation_)) return false;
        buf += n;
        size -= n;
    }
    return !closed_;
}

} // namespace allplay
