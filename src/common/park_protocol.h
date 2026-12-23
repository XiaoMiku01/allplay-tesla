#pragma once

#include "bplist/bplist.h"
#include "park_video.h"
#include "port/platform.h"
#include <chrono>

namespace core::airplay { class EventChannel; struct DeviceInfo; struct VideoPlaybackOffer; struct RtspRequest; struct RtspResponse; }

namespace allplay {

// RTSP owns the negotiated session. The observer inside it always exits
// before the event channel is rekeyed or destroyed.
class ParkProtocol final {
public:
    explicit ParkProtocol(std::shared_ptr<ParkVideo> video);
    ~ParkProtocol();
    static uint64_t additionalFeatures(const ParkVideo* video);
    bool classic(const core::airplay::RtspRequest&, bool active, core::airplay::RtspResponse&);
    core::airplay::VideoPlaybackOffer info(const core::airplay::DeviceInfo& device) const;
    bool begin(const core::bplist::NodePtr& features, core::airplay::EventChannel* events,
               const core::UdpPeer& peer);
    void close();
    static void logProfile(const std::vector<uint8_t>& body);
    static void logRequest(const core::airplay::RtspRequest& req, bool fallback);
    void logSetup(const core::bplist::NodePtr& stream) const;
    bool handles(const core::bplist::NodePtr& stream) const;
    core::bplist::Ptr setup(const core::bplist::NodePtr& stream, const core::PlatformServices* services,
                            const std::vector<uint8_t>& shared, const core::UdpPeer& peer);
    bool teardown(const core::bplist::NodePtr& stream);
    bool command(const std::string& streamId, const core::bplist::NodePtr& root);
private:
    struct Session;
    std::shared_ptr<ParkVideo> video_;
    std::unique_ptr<Session> session_;
    // Only the RTSP thread dispatches /command.
    std::chrono::steady_clock::time_point logWindow_{};
    unsigned loggedCommands_ = 0;
    unsigned loggedVideoParameters_ = 0, loggedProxyParameters_ = 0;
    void logParameters(const core::bplist::NodePtr& root, const char* stream, unsigned& count);
};

} // namespace allplay
