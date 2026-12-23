#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace allplay {
struct ParkState {
    bool active = false, prepared = false, playing = false, visible = false;
    double position = 0, duration = 0, buffered = 0; // seconds
    int error = 0; // CoreMedia error, cleared on stop/new item
};

// All calls are nonblocking. The receiver independently revokes permission
// on stale telemetry even if the phone has not yet processed the update.
class ParkVideo {
public:
    virtual ~ParkVideo() = default;
    virtual void permitUntil(uint64_t monotonicMs) = 0;
    virtual bool allowed() const = 0;
    virtual bool load(const std::string& url, double seconds) = 0;
    virtual void show() = 0;
    virtual void play(bool playing) = 0;
    virtual void seek(double seconds) = 0;
    virtual void stop() = 0;
    virtual ParkState state() const = 0;
};
} // namespace allplay
