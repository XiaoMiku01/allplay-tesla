// Exercise the phone's command envelopes without opening sockets or fetching media.
#include "park_protocol.h"
#include "airplay/event_channel.h"
#include "airplay/info.h"
#include "airplay/rtsp.h"
#include "iap2/wireless_client.h"
#include "rootd_iap2.h"
#include "video_pacing.h"
#include "carplay_controls.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unistd.h>

namespace {
using namespace core::bplist;
using namespace std::chrono_literals;

#define CHECK(expr) do { if (!(expr)) { \
    std::printf("park diagnostics failed at line %d: %s\n", __LINE__, #expr); \
    std::exit(1); } } while (0)

struct Stream final : core::ITcpStream {
    std::atomic<unsigned>* failedWrites;
    explicit Stream(std::atomic<unsigned>* writes) : failedWrites(writes) {}
    int read(uint8_t*, size_t, int) override { std::this_thread::sleep_for(1ms); return 0; }
    bool writeAll(const uint8_t*, size_t) override {
        if (!failedWrites) return true;
        ++*failedWrites;
        return false;
    }
    void close() override {}
};
struct Listener final : core::ITcpListener {
    std::atomic<unsigned>* failedWrites = nullptr;
    bool start(const std::string&, uint16_t, std::string*) override { return true; }
    std::unique_ptr<core::ITcpStream> accept(int) override { return std::make_unique<Stream>(failedWrites); }
    uint16_t port() const override { return 1; }
    void stop() override {}
};
struct Video final : allplay::ParkVideo {
    int loads = 0, plays = 0;
    std::atomic<bool> permitted{true};
    void permitUntil(uint64_t) override {}
    bool allowed() const override { return permitted; }
    bool load(const std::string&, double) override { ++loads; return true; }
    void play(bool on) override { if (on) ++plays; }
    void show() override {}
    void seek(double) override {}
    void stop() override {}
    allplay::ParkState state() const override { return {true}; }
};

NodePtr decode(const Ptr& value) {
    auto bytes = serialize(value);
    auto node = parse(bytes.data(), bytes.size());
    CHECK(node);
    return node;
}

void capabilities() {
    core::airplay::DeviceInfo info;
    info.name = ALLPLAY_RECEIVER_NAME;
    info.width = CARPLAY_WIDE;
    info.height = CARPLAY_NATIVE_WIDE_HEIGHT;
    info.splitWidth = CARPLAY_SPLIT_WIDTH;
    info.splitHeight = CARPLAY_SPLIT_HEIGHT;
    info.fps = allplay::VideoPacing::hz;
    auto video = std::make_shared<Video>();
    allplay::ParkProtocol park(video);
    const core::iap2::WirelessTriggerConfig wireless;
    CHECK(wireless.airPlayPort == ALLPLAY_AIRPLAY_PORT);
    allplay::ParkProtocol disabled(nullptr);
    const auto plain = core::airplay::buildInfoPlist(info, disabled.info(info));
    disabled.logProfile(plain);
    CHECK(plain == core::airplay::buildInfoPlist(info));
    const auto legacy = parse(plain.data(), plain.size());
    CHECK(legacy && !dictGet(legacy, "videoPlaybackInfo") && !dictGet(legacy, "playbackCapabilities"));
    for (bool allowed : {false, true}) {
        video->permitted = allowed;
        const auto bytes = core::airplay::buildInfoPlist(info, park.info(info));
        park.logProfile(bytes);
        const auto root = parse(bytes.data(), bytes.size());
        CHECK(root && uintOf(dictGet(root, "features")) == 0x200615653AEF3ULL);
        CHECK(strOf(dictGet(root, "name")) == wireless.name);
        CHECK(strOf(dictGet(root, "model")) == wireless.model);
        CHECK(strOf(dictGet(root, "sourceVersion")) == wireless.sourceVersion);
        CHECK(strOf(dictGet(root, "srcvers")) == wireless.sourceVersion);
        const auto display = arrGet(dictGet(root, "displays"), 0);
        CHECK(uintOf(dictGet(display, "type")) == 110);
        CHECK(dictGet(display, "initialViewArea") && uintOf(dictGet(display, "initialViewArea")) == 0);
        CHECK(uintOf(dictGet(display, "maxFPS")) == 60);
        CHECK(uintOf(dictGet(display, "width")) == 1920);
        CHECK(uintOf(dictGet(display, "height")) == 1080);
        const auto period = dictGet(display, "refreshRate");
        CHECK(period && period->type == NodeType::Real && std::abs(period->r - 1.0 / 60) < 1e-9);
        const auto areas = dictGet(display, "viewAreas");
        CHECK(areas && areas->array.size() == 2);
        for (const auto& full : {display, arrGet(areas, 0), dictGet(arrGet(areas, 0), "safeArea")}) {
            CHECK(uintOf(dictGet(full, "widthPixels")) == 1920);
            CHECK(uintOf(dictGet(full, "heightPixels")) == 1080);
        }
        CHECK(uintOf(dictGet(arrGet(areas, 1), "widthPixels")) == 1188);
        CHECK(uintOf(dictGet(arrGet(areas, 1), "heightPixels")) == 1028);
        const auto top = dictGet(root, "playbackCapabilities");
        CHECK(top && top->type == NodeType::Dict && top->dict.size() == 7);
        CHECK(!dictGet(root, "videoPlaybackAllowed"));
        const auto playback = dictGet(root, "videoPlaybackInfo");
        CHECK(strOf(dictGet(playback, "featuresEx")) == "865TVmEAAgAB");
        const auto permission = dictGet(playback, "videoPlaybackAllowed");
        CHECK(permission && permission->type == NodeType::Bool && permission->b == allowed);
        const auto caps = dictGet(playback, "playbackCapabilities");
        CHECK(caps && caps->dict.size() == 7);
        for (auto key : {"supportsOfflineHLS", "supportsAirPlayVideoWithSharePlay",
                         "supportsInterstitials", "supportsIntegratedTimeline", "supportsAVMetrics",
                         "supportsUIForAudioOnlyContent", "supportsFPSSecureStop"}) {
            const auto flag = dictGet(caps, key);
            CHECK(flag && flag->type == NodeType::Bool && !flag->b);
            const auto external = dictGet(top, key);
            CHECK(external && external->type == NodeType::Bool && external->b == flag->b);
        }
    }
    // The alias pair follows the actual full area, never the split or a hardcoded 1080p.
    info.width = 1280;
    info.height = 720;
    info.splitWidth = info.splitHeight = info.fps = 0;
    const auto bytes = core::airplay::buildInfoPlist(info, park.info(info));
    park.logProfile(bytes);
    const auto display = arrGet(dictGet(parse(bytes.data(), bytes.size()), "displays"), 0);
    CHECK(uintOf(dictGet(display, "width")) == 1280 && uintOf(dictGet(display, "height")) == 720);
    CHECK(!dictGet(display, "refreshRate"));
}

void routeDiagnostics() {
    using allplay::ParkProtocol;
    ParkProtocol::logProfile(serialize(dict({
        {"model", str("PRIVATE_MODEL")}, {"manufacturer", str("PRIVATE_MANUFACTURER")},
        {"sourceVersion", str("PRIVATE_SOURCE")}, {"protovers", str("PRIVATE_PROTO")},
        {"features", u(17)}, {"videoPlaybackInfo", dict({{"featuresEx", str("AAAAAAAAAAAA")}})}
    })));
    core::airplay::RtspRequest req;
    req.method = "POST";
    req.version = "HTTP/1.1";
    req.body = {1, 2, 3};
    for (auto path : {"/PLAY", "/reverse", "/rate", "/scrub", "/playback-info", "/stop", "/action",
                      "/info", "/command"}) {
        req.uri = std::string("rtsp://PRIVATE_HOST/PRIVATE_PATH") + path + "?token=PRIVATE_TOKEN";
        ParkProtocol::logRequest(req, false);
        ParkProtocol::logRequest(req, true);
    }
    req.method = "GET";
    req.version = "RTSP/1.0";
    req.uri = "/PRIVATE_PATH?dest=/play";
    ParkProtocol::logRequest(req, true);
    req.method = "PRIVATE_METHOD";
    req.version = "PRIVATE_PROTOCOL";
    req.uri = "/PRIVATE_PATH#PRIVATE_FRAGMENT";
    ParkProtocol::logRequest(req, false);
    ParkProtocol::logRequest(req, true);
}

void permissionRetry() {
    // Keep the event connection open but fail writes. Each state gets one
    // retry, with no implicit playback or endless retry loop.
    std::atomic<unsigned> writes{0};
    auto listener = std::make_unique<Listener>();
    listener->failedWrites = &writes;
    core::airplay::EventChannel events(std::move(listener), std::vector<uint8_t>(32), 800, 600);
    auto video = std::make_shared<Video>();
    allplay::ParkProtocol park(video);
    core::UdpPeer peer;
    peer.valid = true;
    CHECK(park.begin(decode(array({str("videoPlayback")})), &events, peer));
    for (unsigned expected : {2u, 4u}) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (writes < expected) {
            CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(5ms);
        }
        std::this_thread::sleep_for(250ms);
        CHECK(writes == expected);
        CHECK(events.videoAllowedReply(events.controlsGeneration(), video->allowed()) == -1);
        video->permitted = false;
    }
    park.close();
    CHECK(!video->loads && !video->plays);
}

void exchange() {
    const std::vector<uint8_t> dummy(32);
    core::airplay::EventChannel events(std::make_unique<Listener>(), dummy, 800, 600);
    auto video = std::make_shared<Video>();
    allplay::ParkProtocol park(video);
    CHECK(!park.command("", decode(dict({{"type", str("forceKeyFrame")}}))));
    CHECK(!park.command("", decode(dict({{"type", str("setVideoPlaybackParameters")},
                                         {"maxHeight", u(720)}}))));
    core::UdpPeer peer;
    peer.valid = true;
    const auto playerId = str("a6b27562-b43a-4f2d-b75f-82391e250194");
    auto player = decode(dict({{"type", u(130)}, {"controlType", u(1)}, {"clientTypeUUID", playerId}}));
    park.logSetup(player);
    CHECK(park.begin(decode(array({str("videoPlayback")})), &events, peer));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!events.controlsGeneration()) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }

    // Synthetic fields exercise the diagnostic format, not a presumed phone schema.
    auto videoParams = [](Ptr params) {
        return decode(dict({{"type", str("setVideoPlaybackParameters")}, {"params", params}}));
    };
    auto proxyParams = decode(dict({{"type", str("setProxyParameters")}, {"params", dict({
        {"enabled", boolean(true)}, {"port", u(8123)}, {"scheme", str("https")},
        {"proxyUrl", str("https://PRIVATE_NAME.example")}, {"proxyPort", u(12345)},
        {"proxyPSK", str("h264")}, {"proxyPSKIdentity", str("PRIVATE_IDENTITY")},
        {"proxyHost", str("PRIVATE_HOST")}, {"userID", u(987654321)}, {"token", str("h264")},
        {"headers", dict({{"PRIVATE_HEADER", str("PRIVATE_COOKIE")}})},
        {"address", array({u(987654322)})}, {"bad\nPRIVATE_NAME", u(987654323)},
        {"PRIVATE_NAME.example", u(987654324)}, {"opaque", u(987654325)},
        {"nested", core::bplist::data(serialize(dict({{"note", str("PRIVATE_NOTE")}})))}
    })}}));
    CHECK(!park.command("", videoParams(dict({
        {"display", dict({{"width", u(1920)}, {"height", u(1080)}, {"maxFPS", real(59.94)}})},
        {"codecs", array({str("avc1.640028"), str("HEVC")})}, {"resolution", str("1920x1080")},
        {"url", str("https://PRIVATE_MEDIA")}, {"unknown", str("PRIVATE_NOTE")},
        {"data", core::bplist::data({0, 1, 2, 3})}
    }))));
    CHECK(!park.command("", proxyParams));
    CHECK(!park.command("PRIVATE_ID", videoParams(dict({}))));
    CHECK(!park.command("", videoParams(array(std::vector<Ptr>(120, u(5))))));
    CHECK(!park.command("", videoParams(str("PRIVATE_EXTRA"))));
    CHECK(!park.command("", videoParams(dict({}))));
    Ptr deep = str("PRIVATE_DEEP");
    for (int i = 0; i < 9; ++i) deep = array({deep});
    CHECK(!park.command("", decode(dict({{"type", str("setProxyParameters")},
        {"params", dict({{"deep", deep}, {"httpPort", str("8888")}})}}))));
    CHECK(!video->loads && !video->plays);

    park.logSetup(decode(dict({{"type", u(102)}})));
    park.logSetup(decode(dict({{"type", u(130)}, {"clientTypeUUID", str("invalid\nPRIVATE_UUID")}})));
    auto wrongControl = decode(dict({{"type", u(130)}, {"controlType", u(9)}, {"clientTypeUUID", playerId}}));
    park.logSetup(wrongControl);
    CHECK(!park.setup(wrongControl, nullptr, dummy, peer));
    park.logSetup(player);
    auto reply = park.setup(player, nullptr, dummy, peer);
    CHECK(reply);
    auto id = std::to_string(uintOf(dictGet(decode(reply), "streamID")));
    auto envelope = [](Ptr payload) {
        return decode(dict({{"type", str("sendData")}, {"params", dict({{"data", payload}})}}));
    };
    auto message = [&](Ptr inner) { return envelope(core::bplist::data(serialize(inner))); };
    auto action = message(dict({{"type", str("customVideoAction")}, {"title", str("PRIVATE_TITLE")}}));
    CHECK(!park.command("9999", action));
    CHECK(!park.command("", action));
    CHECK(!park.command("PRIVATE_ID", action));
    CHECK(park.command(id, envelope(str("PRIVATE_DATA"))));
    CHECK(park.command(id, envelope(core::bplist::data({1,2,3}))));
    CHECK(park.command(id, message(dict({{"type", str("insertPlayQueueItem")},
        {"item", dict({{"Content-Location", str("custom://PRIVATE_MEDIA")}})}}))));
    CHECK(park.command(id, action));
    CHECK(park.command(id, decode(dict({{"type", str("invalid\r\nPRIVATE_TYPE")}}))));
    CHECK(park.command("", decode(dict({{"type", str("requestUI")},
        {"params", dict({{"url", str("videoplayback:")}})}}))));
    CHECK(!video->loads && !video->plays);

    auto item = dict({{"Content-Location", str("https://example.invalid/PRIVATE_URL?token=PRIVATE_TOKEN")}});
    CHECK(park.command(id, message(dict({{"type", str("insertPlayQueueItem")}, {"item", item}}))));
    CHECK(video->loads == 1 && !video->plays);
    CHECK(park.command(id, message(dict({{"type", str("setRate")}, {"rate", real(1)}}))));
    CHECK(video->plays == 1);
    // The log cap must never gate the actual video control channel.
    for (int i = 0; i < 48; ++i) CHECK(park.command(id, action));
    CHECK(!park.command("42", proxyParams));
    CHECK(park.command(id, message(dict({{"type", str("setRate")}, {"rate", real(1)}}))));
    CHECK(video->plays == 2);
}
} // namespace

int main() {
    auto* log = std::tmpfile();
    const int saved = dup(STDERR_FILENO);
    CHECK(log && saved >= 0 && dup2(fileno(log), STDERR_FILENO) >= 0);
    capabilities();
    routeDiagnostics();
    permissionRetry();
    exchange();
    std::fflush(stderr);
    CHECK(dup2(saved, STDERR_FILENO) >= 0);
    close(saved);
    std::rewind(log);
    std::string trace;
    char line[512];
    while (std::fgets(line, sizeof line, log)) trace += line;
    std::fclose(log);
    for (auto expected : {"[ParkVideo]", "stream_type=102", "stream_type=130",
                          "profile=info model=AllPlay1,1 manufacturer=AllPlay sourceVersion=950.7.1 protovers=1.1",
                          "iap2_model_match=1 features=0x615653aee2 bit0=0 bit4=0 bit7=1 bit9=1",
                          "features=0x200615653aef3 bit0=1 bit4=1 bit7=1 bit9=1",
                          "ex_bit0=1 ex_bit64=1 root_caps=1 video_caps=1 width=1920 height=1080 bit35=0 bit49=1 ex_bit35=0 ex_bit49=1",
                          "ex_bit0=1 ex_bit64=1 root_caps=1 video_caps=1 width=1280 height=720",
                          "ex_bit0=-1 ex_bit64=-1 root_caps=0 video_caps=0",
                          "iap2_model_match=0 features=0x11 bit0=1 bit4=1 bit7=0 bit9=0 ex_bit0=0 ex_bit64=0",
                          "fallback=/play method=POST protocol=HTTP/1.1 query=1 bytes=3 result=empty_200",
                          "fallback=/reverse ", "fallback=/rate ", "fallback=/scrub ", "fallback=/playback-info ",
                          "fallback=/stop ", "fallback=/action ", "fallback=/info ", "fallback=/command ",
                          "fallback=other method=GET protocol=RTSP/1.0 query=1",
                          "fallback=other method=other protocol=other query=0",
                          "info=offered allowed=0 screen=1920x1080 maxFPS=60 split=1188x1028",
                          "featuresEx=865TVmEAAgAB videoPlaybackInfo.playbackCapabilities={supportsOfflineHLS=0",
                          "root_caps=mirrored", "permission_sync=retry allowed=1", "permission_sync=retry allowed=0",
                          "route=audio local_allowed=1", "route=player local_allowed=1",
                          "parameters=setVideoPlaybackParameters stream_id=- params=absent maxHeight=uint(720)",
                          "parameters=setProxyParameters stream_id=- params=dict(",
                          "parameters=setProxyParameters stream_id=42", "reason=unhandled_parameters",
                          "width=uint(1920)", "height=uint(1080)", "maxFPS=real(59.94)",
                          "codecs=array(2)[str(avc1.640028),str(HEVC)]", "resolution=str(1920x1080)",
                          "enabled=bool(true)", "port=uint(8123)", "scheme=str(https)",
                          ",scheme=https),proxyPort=uint(12345)", "proxyPSK=str(redacted,",
                          "opaque=uint(redacted)", ",bplist)", "httpPort=str(8888)",
                          "token=str(redacted,", "data=data(len=4)", "stream_id=invalid params=dict(0){}",
                          "truncated=1", "parameter_log=limited parameters=setVideoPlaybackParameters",
                          "clientTypeUUID=A6B27562-B43A-4F2D-B75F-82391E250194",
                          "setup=ignored reason=no_session", "negotiated=1 park_client=player",
                          "stream_id=9999 inner=unparsed_plist", "reason=missing_stream",
                          "command=forceKeyFrame", "result=pass reason=non_video",
                          "command=requestUI", "reason=unknown_stream", "reason=invalid_data",
                          "reason=unsupported_control", "reason=unsupported_scheme", "reason=invalid_plist",
                          "inner=customVideoAction", "reason=unknown_command", "item=accepted",
                          "inner=insertPlayQueueItem", "inner=setRate", "command_log=limited"}) {
        if (trace.find(expected) == std::string::npos) {
            std::fprintf(stderr, "missing %s in trace:\n%s", expected, trace.c_str());
            return 1;
        }
    }
    CHECK(trace.find("PRIVATE_") == std::string::npos);
    CHECK(trace.find("https://") == std::string::npos);
    CHECK(trace.find("rtsp://") == std::string::npos);
    CHECK(trace.find("98765432") == std::string::npos);
}
