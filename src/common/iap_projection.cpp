#include "iap_projection.h"

#include <cstdio>
#include <string>
#include <utility>

namespace allplay {
using namespace core::bplist;
namespace {
bool iapUuid(const NodePtr& node)
{
    auto uuid = strOf(node);
    for (auto& c : uuid)
        if (c >= 'a' && c <= 'f') c -= 'a' - 'A';
    return uuid == "E9459FD0-BCAD-4C45-820F-1E72447EF2F2";
}

Ptr skip(const char* reason)
{
    std::fprintf(stderr, "[iAP2] link=projection setup=skip type=130 reason=%s\n", reason);
    return {};
}
} // namespace

IapProjection::IapProjection(core::iap2::WirelessTriggerConfig config,
                             LocationLink::Generation current, LocationLink::Sender send, bool offered)
    : config_(std::move(config)), current_(std::move(current)), send_(std::move(send)),
      // Let the phone set up the data stream first. Legacy phones can always
      // initiate via the event channel or /command, even without a features list.
      legacy_(config_, current_, send_, !offered, 2000)
{
    std::fprintf(stderr, "[iAP2] link=projection available gps=%d vehicle=%d iAPChannel=%d\n",
                 int(bool(config_.locationFix)), int(bool(config_.vehicleStatus)), int(offered));
}

IapProjection::~IapProjection() { stop(); }

void IapProjection::stop()
{
    if (link_) link_->disconnect();
    tunnel_.reset(); // join the reader and its callbacks before releasing the link
    link_.reset();
    connection_.reset();
}

Ptr IapProjection::response() const
{
    std::vector<std::pair<std::string, Ptr>> fields{
        {"type", u(130)}, {"streamID", u(1)}, {"dataPort", u(tunnel_->port())}};
    if (connection_) fields.emplace_back("streamConnectionID", u(*connection_));
    return dict(std::move(fields));
}

Ptr IapProjection::setup(const NodePtr& stream, const core::PlatformServices* services,
                         const std::vector<uint8_t>& shared, const core::UdpPeer& peer)
{
    if (uintOf(dictGet(stream, "type")) != 130) return {};
    const auto uuid = dictGet(stream, "clientTypeUUID");
    if (!iapUuid(uuid)) return skip(uuid ? "other_uuid" : "missing_uuid");
    if (!peer.valid || shared.empty() || !config_.sessionData()) return skip("unavailable");
    const auto seed = dictGet(stream, "seed"), id = dictGet(stream, "streamConnectionID");
    if (!seed || seed->type != NodeType::Uint) return skip("invalid_seed");
    if (id && id->type != NodeType::Uint) return skip("invalid_connection");
    std::optional<uint64_t> connection;
    if (id) connection = uintOf(id);
    if (tunnel_ && !tunnel_->finished() && !link_->finished() &&
        seed_ == uintOf(seed) && connection_ == connection) {
        std::fputs("[iAP2] link=projection setup=reuse type=130\n", stderr);
        return response();
    }
    if (!services || !services->makeTcpListener) return skip("no_listener");
    auto listener = services->makeTcpListener();
    std::string error;
    if (!listener || !listener->start("", 0, &error) || !listener->port()) return skip("listen_failed");

    legacy_.disconnect();
    stop();
    seed_ = uintOf(seed);
    connection_ = connection;
    auto cfg = config_;
    cfg.projectionTunnel = true;
    link_ = std::make_unique<LocationLink>(std::move(cfg), current_, send_);
    auto* link = link_.get();
    tunnel_ = std::make_unique<IapTunnel>(std::move(listener), shared, seed_, peer,
        [link] { link->tunnelConnected(); },
        [link](const auto& data) { link->feed(data); },
        [link] { link->disconnect(); });
    std::fprintf(stderr, "[iAP2] link=projection setup=listening type=130 has_connection_id=%d\n",
                 int(connection_.has_value()));
    return response();
}

void IapProjection::teardown(const NodePtr& stream)
{
    if (!tunnel_ || uintOf(dictGet(stream, "type")) != 130) return;
    const auto uuid = dictGet(stream, "clientTypeUUID"), sid = dictGet(stream, "streamID");
    const auto seed = dictGet(stream, "seed"), id = dictGet(stream, "streamConnectionID");
    if ((uuid && !iapUuid(uuid)) || (sid && uintOf(sid) != 1) ||
        (seed && (seed->type != NodeType::Uint || uintOf(seed) != seed_)) ||
        (id && (id->type != NodeType::Uint || !connection_ || uintOf(id) != *connection_))) return;
    std::fputs("[iAP2] link=projection teardown type=130\n", stderr);
    stop();
}

} // namespace allplay
