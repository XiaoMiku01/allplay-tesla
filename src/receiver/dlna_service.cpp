#include "dlna_service.h"
#include "dlna_http.h"
#include "dlna_renderer.h"
#include "dlna_ssdp.h"
#include "airplay/server.h"
#include "hotspot.h"
#include "park_player.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <openssl/evp.h>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace allplay {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// A stable, service-specific UUIDv8. Never advertise the CarPlay ID itself.
std::string deviceUuid(const std::string& id) {
    const auto name = "AllPlay/MediaRenderer/1/" + id;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned length = 0;
    if (id.empty() || !EVP_Digest(name.data(), name.size(), digest, &length, EVP_sha256(), nullptr)
        || length < 16) return {};
    digest[6] = (digest[6] & 15) | 0x80;
    digest[8] = (digest[8] & 63) | 0x80;
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (unsigned i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) result += '-';
        result += hex[digest[i] >> 4];
        result += hex[digest[i] & 15];
    }
    return result;
}

std::string phoneAddress(const core::UdpPeer& peer) {
    in6_addr addr{};
    std::memcpy(&addr, peer.address.data(), sizeof addr);
    char text[INET_ADDRSTRLEN];
    if (!peer.valid || peer.scope || !IN6_IS_ADDR_V4MAPPED(&addr) ||
        !inet_ntop(AF_INET, peer.address.data() + 12, text, sizeof text)) return {};
    return text;
}

bool currentLink(Hotspot& ap, const std::string& phone) {
    return !phone.empty() && hotspot_read(HOTSPOT_PATH, &ap) &&
           hotspot_contains(&ap, phone.c_str()) && if_nametoindex(ap.ifname) == ap.index;
}
} // namespace

DlnaService::DlnaService(const core::airplay::Receiver& rx, ParkPlayer& player, ParkVideo& route)
    : worker([this, &rx, &player, &route] { run(rx, player, route); }) {}

DlnaService::~DlnaService() {
    closing = true;
    worker.join();
}

void DlnaService::run(const core::airplay::Receiver& rx, ParkPlayer& player, ParkVideo& route) {
    const auto uuid = deviceUuid(rx.info().deviceId);
    if (uuid.empty()) {
        std::fputs("[DLNA] ready=0 reason=identity\n", stderr);
        return;
    }
    auto retry = Clock::time_point{};
    auto nextLog = Clock::time_point{};
    const auto unavailable = [&](const char* reason) {
        retry = Clock::now() + 2s;
        if (Clock::now() < nextLog) return;
        std::fprintf(stderr, "[DLNA] ready=0 reason=%s\n", reason);
        nextLog = Clock::now() + 30s;
    };
    while (!closing) {
        std::this_thread::sleep_for(50ms);
        const auto permission = player.permissionGeneration();
        const auto connection = rx.controlsGeneration();
        if (!permission || !connection || Clock::now() < retry) continue;
        const auto peer = rx.pairedPhone();
        const auto phone = phoneAddress(peer);
        Hotspot ap{};
        if (!currentLink(ap, phone)) {
            unavailable(phone.empty() ? "peer" : "hotspot");
            continue;
        }
        DlnaRenderer renderer(route, phone, ap.ip);
        DlnaHttp http;
        DlnaSsdp ssdp;
        if (!http.start(ap.ip, phone, uuid, renderer)) {
            unavailable("http");
            continue;
        }
        if (!ssdp.start(ap.ip, ap.index, phone, uuid, http.port())) {
            unavailable("ssdp");
            continue;
        }
        std::fprintf(stderr, "[DLNA] ready=1 interface=%s port=%u\n", ap.ifname, unsigned(http.port()));
        auto checkLink = Clock::now() + 500ms;
        auto tick = Clock::now();
        while (!closing && player.permissionGeneration() == permission &&
               rx.controlsGeneration() == connection) {
            const auto current = rx.pairedPhone();
            if (!current.valid || current.address != peer.address) break;
            const auto now = Clock::now();
            if (now >= checkLink) {
                Hotspot link{};
                if (!currentLink(link, phone) || !hotspot_equal(&ap, &link)) break;
                checkLink = now + 500ms;
            }
            if (now >= tick) {
                renderer.tick();
                tick = now + 50ms;
            }
            ssdp.poll();
            http.poll();
            std::this_thread::sleep_for(10ms);
        }
        // Also discard SetAVTransportURI, queued tracks and subscriptions
        // across even a brief permission loss or peer change.
        route.stop();
        ssdp.stop();
        http.stop();
        std::fputs("[DLNA] ready=0 stopped=1\n", stderr);
    }
}
} // namespace allplay
