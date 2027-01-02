#pragma once

#include "port/media.h"
#include <atomic>
#include <chrono>
#include <memory>

namespace allplay {
// One iPhone AAC burst is 18 blocks (~384 ms at 48 kHz). Require both a full
// burst and enough resampled frames. Keep the timed jitter margin on recovery.
inline bool audioPrebufferReady(bool music, bool initial, size_t blocks, size_t frames) {
    if (!music) return frames >= 3840;
    return initial && blocks >= 18 && frames >= 18 * 1024;
}
} // namespace allplay

// The navigation PCM itself stays enabled even when no prompt is playing.
// Bridge short gaps between consecutive 101 streams on the volume test page.
class PromptActivity {
    using Clock = std::chrono::steady_clock;
    std::atomic<Clock::time_point> until{Clock::time_point{}};
public:
    void written(Clock::time_point now = Clock::now()) {
        until.store(now + std::chrono::milliseconds(400));
    }
    bool active(Clock::time_point now = Clock::now()) const { return now < until.load(); }
    void clear() { until.store(Clock::time_point{}); }
};

// An empty media device keeps the lab in decode-only mode. Without a separate
// mono prompt device the lab sends all streams to its stereo media device.
std::unique_ptr<core::IAudioOutput> makeAudioOutput(const char* media, const char* prompt,
                                                   bool cabin = false, PromptActivity* activity = nullptr);

// Only the receiver that successfully bound port 7000 may clean up on restart.
void recoverMediaRoute();

// Exercise only the named media PCM with digital silence, without a phone.
int checkMediaOutput();
