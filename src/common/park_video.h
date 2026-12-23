#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace core { struct UdpPeer; }

namespace allplay {
class ParkProxy;
struct ParkPhoneMedia;
struct ParkResource {
    std::vector<uint8_t> bytes;
    std::string redirect;
};

struct ParkResources {
    std::shared_ptr<const ParkProxy> proxy;
    // Synchronous on the demuxer worker only. Never opens an app URL locally.
    using Cancel = std::function<bool()>;
    std::function<bool(const std::string&, ParkResource&, const Cancel&)> fetch;
    std::shared_ptr<const ParkPhoneMedia> phoneMedia;
};
bool parkAppUrl(const std::string& url);

struct ParkState {
    bool active = false, prepared = false, playing = false, visible = false;
    double position = 0, duration = 0, buffered = 0; // seconds
    int error = 0; // CoreMedia error, cleared on stop/new item
    bool muted = false, playWhenReady = false;
    uint64_t shown = 0, dropped = 0, decoded = 0;
    unsigned volume = 100;
};

// All calls are nonblocking. The receiver independently revokes permission
// on stale telemetry even if the phone has not yet processed the update.
class ParkVideo {
public:
    virtual ~ParkVideo() = default;
    virtual void permitUntil(uint64_t monotonicMs) = 0;
    virtual bool allowed() const = 0;
    virtual bool load(const std::string& url, double seconds) = 0;
    virtual bool loadWithResources(const std::string& url, double seconds,
                                   std::shared_ptr<ParkResources>) { return load(url, seconds); }
    virtual void mute(bool) {}
    virtual void volume(unsigned) {}
    // Supplied at construction by the receiver. The shared protocol core
    // does not link a network client or retain raw proxy parameters.
    using ProxyFactory = std::function<std::shared_ptr<const ParkProxy>(const core::UdpPeer&,
        const std::string&, uint16_t, const std::vector<uint8_t>&, const std::vector<uint8_t>&,
        const std::string&)>;
    ProxyFactory createProxy;
    virtual void show() = 0;
    virtual void play(bool playing) = 0;
    virtual void seek(double seconds) = 0;
    virtual void stop() = 0;
    virtual ParkState state() const = 0;
};
} // namespace allplay
