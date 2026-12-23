#pragma once

#include "airplay/rtsp.h"
#include "park_video.h"

namespace allplay {
class ParkResourceChannel;

// Owned by a negotiated ParkProtocol session. Calls are serialized by
// that session's mutex. Only the demuxer invokes the resource callback.
class ParkClassic final {
public:
    explicit ParkClassic(ParkVideo& video) : video_(video) {}
    ~ParkClassic() { reset(); }
    ParkClassic(const ParkClassic&) = delete;
    ParkClassic& operator=(const ParkClassic&) = delete;

    static bool handles(const core::airplay::RtspRequest& req);
    core::airplay::RtspResponse handle(const core::airplay::RtspRequest& req,
                                       std::shared_ptr<const ParkProxy> proxy = {});
    bool active() const { return active_; }
    void tick();
    void reset();

private:
    void stopItem();
    ParkVideo& video_;
    bool active_ = false;
    double fraction_ = 0;
    std::string session_, uuid_, reverseSession_;
    std::shared_ptr<core::airplay::ReverseEvents> reverse_;
    std::shared_ptr<ParkResourceChannel> transfer_;
};

} // namespace allplay
