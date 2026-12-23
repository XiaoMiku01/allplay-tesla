#pragma once

#include "bplist/bplist.h"
#include "iap_tunnel.h"
#include "location_link.h"
#include "port/platform.h"

#include <optional>

namespace allplay {

// Exists only on a verified CarPlay session. SETUP / TEARDOWN run on RTSP's
// thread. An event-channel callback may concurrently feed the legacy path.
class IapProjection final {
public:
    IapProjection(core::iap2::WirelessTriggerConfig config,
                  LocationLink::Generation current, LocationLink::Sender send, bool offered);
    ~IapProjection();
    void feed(const std::vector<uint8_t>& bytes) { legacy_.feed(bytes); }
    core::bplist::Ptr setup(const core::bplist::NodePtr& stream,
                            const core::PlatformServices* services,
                            const std::vector<uint8_t>& shared, const core::UdpPeer& peer);
    void teardown(const core::bplist::NodePtr& stream);

private:
    void stop();
    core::bplist::Ptr response() const;

    core::iap2::WirelessTriggerConfig config_;
    LocationLink::Generation current_;
    LocationLink::Sender send_;
    LocationLink legacy_;
    uint64_t seed_ = 0;
    std::optional<uint64_t> connection_;
    std::unique_ptr<LocationLink> link_;
    std::unique_ptr<IapTunnel> tunnel_;
};

} // namespace allplay
