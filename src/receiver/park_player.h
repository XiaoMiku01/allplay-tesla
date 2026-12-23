#pragma once

#include "park_video.h"

struct AVFrame;
struct AVBufferRef;

namespace allplay {

// Commands only invalidate work or update intent. All demuxing, seeking and
// decoding is serialized on one worker, outside the video and control loops.
class ParkPlayer final : public ParkVideo {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    ParkPlayer(AVBufferRef* device, int frameReady);
    ~ParkPlayer() override;
    void permitUntil(uint64_t monotonicMs) override;
    bool allowed() const override;
    bool load(const std::string &url, double seconds) override;
    void show() override;
    bool failureNotice() const;
    void play(bool playing) override;
    void seek(double seconds) override;
    void stop() override;
    ParkState state() const override;
    std::shared_ptr<AVFrame> frame() const;
};

} // namespace allplay
