#pragma once

#include "park_video.h"

struct AVFrame;
struct AVBufferRef;
struct AVFormatContext;
struct AVStream;

namespace allplay {

namespace detail {
// The logical playhead stays relative to the start of the whole presentation.
int seekParkVideo(AVFormatContext& format, const AVStream& video, double origin,
                  double position, bool initial);
}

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
    bool loadWithResources(const std::string &url, double seconds,
                           std::shared_ptr<ParkResources> resources) override;
    void show() override;
    bool failureNotice() const;
    void play(bool playing) override;
    void mute(bool muted) override;
    void volume(unsigned percent) override;
    uint64_t permissionGeneration() const;
    void seek(double seconds) override;
    void stop() override;
    ParkState state() const override;
    std::shared_ptr<AVFrame> frame() const;
};

} // namespace allplay
