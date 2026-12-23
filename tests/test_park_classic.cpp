// Exercise the parked HTTP control path without a network or media backend.
#include "park_classic.h"
#include "park_protocol.h"
#include "airplay/event_channel.h"
#include "bplist/bplist.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <future>
#include <thread>

namespace {
using namespace core::airplay;
using namespace core::bplist;
using namespace std::chrono_literals;
using Bytes = std::vector<uint8_t>;

struct Video final : allplay::ParkVideo {
    bool permitted = true, revokeOnLoad = false;
    unsigned loads = 0, plays = 0, stops = 0, seeks = 0;
    std::string address;
    allplay::ParkState current;
    std::shared_ptr<allplay::ParkResources> resources;
    bool allowed() const override { return permitted; }
    void permitUntil(uint64_t) override {}
    bool load(const std::string& url, double seconds) override {
        ++loads;
        address = url;
        current.active = true;
        current.position = seconds;
        if (revokeOnLoad) permitted = false;
        return true;
    }
    bool loadWithResources(const std::string& url, double seconds,
                           std::shared_ptr<allplay::ParkResources> r) override {
        resources = std::move(r);
        return load(url, seconds);
    }
    void show() override { current.visible = true; }
    void play(bool on) override { ++plays; current.playing = on; }
    void seek(double pos) override { ++seeks; current.position = pos; }
    void stop() override { ++stops; current = {}; }
    allplay::ParkState state() const override { return current; }
};

RtspRequest request(std::string uri, Bytes body = {}, const char* method = "POST") {
    RtspRequest req;
    req.version = "HTTP/1.1";
    req.method = method;
    req.uri = std::move(uri);
    req.body = std::move(body);
    req.verifiedPeer.valid = true;
    req.encrypted = true;
    return req;
}

Bytes item(const std::string& url) {
    return serialize(dict({{"Content-Location", str(url)}, {"Start-Position-Seconds", real(2.5)},
                           {"uuid", str("item-id")}}));
}

void direct() {
    Video video;
    allplay::ParkClassic classic(video);
    const std::string url = "https://example.invalid/video.mp4?private=1";
    auto play = request("/play", item(url));
    assert(!classic.handles(request("/info?next=/play")));
    assert(!classic.handles(request("/foo/play")));
    assert(!classic.handles(request("rtsp://example.invalid/foo/play")));
    assert(classic.handle(request("/rate?value=1")).status == 409);
    assert(classic.handle(request("/stop")).status == 409);
    assert(classic.handle(request("/scrub?position=1")).status == 409);
    classic.tick();
    classic.reset();
    assert(!video.stops && !video.plays && !video.seeks);
    play.encrypted = false;
    assert(classic.handle(play).status == 403);
    play.encrypted = true;
    play.verifiedPeer.valid = false;
    assert(classic.handle(play).status == 403);
    play.verifiedPeer.valid = true;
    video.permitted = false;
    assert(classic.handle(play).status == 403);
    video.permitted = true;
    for (const char* bad : {"", "file:///etc/file", "skd://key", "https://a:b@host/x", "https://x/\r\n"}) {
        assert(classic.handle(request("/play", item(bad))).status == 400);
    }
    assert(classic.handle(request("/play", item("apple://a/master.m3u8"))).status == 501);
    assert(!video.loads);
    assert(classic.handle(play).status == 200 && classic.active());
    assert(video.loads == 1 && video.address == url && video.current.position == 2.5);
    assert(video.current.visible && video.current.playing);
    assert(classic.handle(request("/rate?value=0.0")).status == 200 && !video.current.playing);
    for (auto path : {"/rate?value=1&value=0", "/rate?value=2", "/scrub?position=-1",
                      "/scrub?position=nan", "/scrub?position=1x", "/scrub"}) {
        assert(classic.handle(request(path)).status == 400);
    }
    assert(!video.seeks && !video.current.playing);
    assert(classic.handle(request("/rate?value=1")).status == 200 && video.current.playing);
    assert(classic.handle(request("/scrub?position=3.125")).status == 200 && video.current.position == 3.125);
    video.current.prepared = true;
    video.current.duration = 90;
    auto response = classic.handle(request("/playback-info", {}, "GET"));
    assert(response.header("Content-Type") == "text/x-apple-plist+xml");
    const std::string content(response.body.begin(), response.body.end());
    assert(content.find("<key>position</key><real>3.125000") != std::string::npos);
    assert(content.find("<key>readyToPlay</key><true/>") != std::string::npos);
    assert(content.find("private") == std::string::npos);
    response = classic.handle(request("/scrub", {}, "GET"));
    assert(std::string(response.body.begin(), response.body.end()).find("duration: 90") == 0);
    assert(classic.handle(request("/stop")).status == 200 && !classic.active());
    assert(video.stops == 1);
    const auto text = "Content-Location: " + url + "\r\nStart-Position: 0.25\r\n";
    assert(classic.handle(request("/play", Bytes(text.begin(), text.end()))).status == 200);
    classic.tick();
    video.current.duration = 80;
    video.current.prepared = true;
    classic.tick();
    classic.tick();
    assert(video.seeks == 2 && video.current.position == 20);
    video.permitted = false;
    classic.tick();
    assert(video.stops == 2 && !classic.active());
    video.permitted = true;
    video.revokeOnLoad = true;
    auto plays = video.plays;
    assert(classic.handle(play).status == 403 && video.plays == plays && !classic.active());
    video.permitted = true;
    video.revokeOnLoad = false;
    auto timed = request("rtsp://example.invalid/PLAY", serialize(dict({
        {"Content-Location", str(url)},
        {"Start-Position", dict({{"value", u(2150)}, {"timescale", u(1000)}})}
    })));
    timed.version = "RTSP/1.0";
    assert(classic.handle(timed).status == 200 && video.current.position == 2.15);
    auto remove = request("/action", serialize(dict({
        {"type", str("playlistRemove")}, {"params", dict({{"item", dict({{"uuid", str("item-id")}})}})}
    })));
    assert(classic.handle(remove).status == 409 && classic.active());
    assert(classic.handle(play).status == 200);
    assert(classic.handle(remove).status == 200 && !classic.active());
}

void reverse() {
    Video video;
    allplay::ParkClassic classic(video);
    auto req = request("/reverse");
    req.reverse = std::make_shared<ReverseEvents>();
    req.headers = {{"X-Apple-Session-ID","session1"}, {"Upgrade","PTTH/1.0"}};
    assert(classic.handle(req).status == 400);
    req.headers.emplace_back("Connection", "Upgrade");
    assert(classic.handle(req).status == 101);
    const std::string url = "apple://app/master.m3u8?a=1&b=2";
    req.uri = "/play";
    req.body = item(url);
    assert(classic.handle(req).status == 200 && video.resources && video.resources->fetch);
    auto fetch = [&] {
        return std::async(std::launch::async, [res = video.resources, url] {
            allplay::ParkResource out;
            if (!res->fetch(url, out, [] { return false; })) return Bytes{};
            return std::move(out.bytes);
        });
    };
    auto nextEvent = [&] {
        auto until = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < until) {
            if (auto event = req.reverse->take()) {
                assert(event->find("POST /event HTTP/1.1\r\n") == 0);
                assert(event->find("master.m3u8?a=1&amp;b=2") != std::string::npos);
                const std::string marker = "<key>FCUP_Response_RequestID</key><integer>";
                auto index = event->find(marker);
                assert(index != std::string::npos);
                return std::stoull(event->substr(index + marker.size()));
            }
            std::this_thread::sleep_for(1ms);
        }
        assert(false);
        return 0ull;
    };
    auto task = fetch();
    const auto id = nextEvent();
    const Bytes playlist{'#','E','X','T','M','3','U','\n'};
    auto action = [&](uint64_t number) {
        req.uri = "/action";
        req.body = serialize(dict({{"type", str("unhandledURLResponse")}, {"params", dict({
            {"FCUP_Response_RequestID", u(number)}, {"FCUP_Response_URL", str(url)},
            {"FCUP_Response_StatusCode", u(200)}, {"FCUP_Response_Data", core::bplist::data(playlist)}
        })}}));
        return classic.handle(req).status;
    };
    assert(action(id + 1) == 409);
    req.headers[0].second = "other";
    assert(action(id) == 403);
    req.headers[0].second = "session1";
    assert(action(id) == 200 && task.get() == playlist);
    assert(action(id) == 409);
    auto pending = fetch();
    assert(nextEvent() != id);
    classic.reset();
    assert(pending.wait_for(1s) == std::future_status::ready && pending.get().empty());
    assert(!classic.active() && video.stops == 1);
    assert(fetch().get().empty() && !req.reverse->take());
}

// One encrypted stream, fragmented reads. The peer acknowledges the
// reverse POST, then issues another RTSP request over the same connection.
struct Wire {
    Bytes input;
    size_t pos = 0;
    ControlKeys keys{};
    ControlCipher peer{keys};
    std::vector<std::string> messages;
    std::atomic<bool> done{false};
    void send(const std::string& s) {
        input = peer.encrypt(reinterpret_cast<const uint8_t*>(s.data()), s.size());
        pos = 0;
    }
};

struct Stream final : core::ITcpStream {
    Wire& w;
    explicit Stream(Wire& wire) : w(wire) {}
    core::UdpPeer peerAddress() const override { core::UdpPeer p; p.valid = true; return p; }
    int read(uint8_t* out, size_t n, int) override {
        auto count = std::min({n, size_t(9), w.input.size() - w.pos});
        if (!count) return -1;
        std::copy_n(w.input.data() + w.pos, count, out);
        w.pos += count;
        return int(count);
    }
    bool writeAll(const uint8_t* data, size_t n) override {
        w.peer.feed(data, n);
        Bytes plain;
        while (w.peer.next(&plain)) w.messages.emplace_back(plain.begin(), plain.end());
        assert(!w.peer.failed());
        if (w.messages.size() == 2)
            w.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"
                   "POST /command RTSP/1.0\r\nCSeq: 7\r\nConnection: close\r\n\r\n");
        return true;
    }
    void close() override {}
};
struct Listener final : core::ITcpListener {
    std::unique_ptr<core::ITcpStream> first;
    explicit Listener(std::unique_ptr<core::ITcpStream> stream) : first(std::move(stream)) {}
    bool start(const std::string&, uint16_t, std::string*) override { return true; }
    std::unique_ptr<core::ITcpStream> accept(int) override {
        if (first) return std::move(first);
        std::this_thread::sleep_for(1ms);
        return {};
    }
    uint16_t port() const override { return 1; }
    void stop() override {}
};

void wireTest() {
    Wire w;
    w.send("POST /reverse HTTP/1.1\r\nX-Apple-Session-ID: Test\r\n"
           "Connection: Upgrade\r\nUpgrade: PTTH/1.0\r\n\r\n");
    Video video;
    allplay::ParkClassic classic(video);
    RtspServer server;
    server.setCipher(std::make_shared<ControlCipher>(w.keys));
    server.setOnDisconnect([&] { w.done = true; });
    auto message = std::make_shared<const std::string>("POST /event HTTP/1.1\r\nContent-Length: 0\r\n\r\n");
    server.start(std::make_unique<Listener>(std::make_unique<Stream>(w)), [&](const RtspRequest& req) {
        assert(req.encrypted && req.verifiedPeer.valid && req.reverse);
        if (req.uri == "/reverse") {
            auto response = classic.handle(req);
            assert(response.status == 101 && req.reverse->post(message));
            return response;
        }
        assert(req.uri == "/command");
        return RtspResponse::ok();
    });
    auto limit = std::chrono::steady_clock::now() + 3s;
    while (!w.done && std::chrono::steady_clock::now() < limit) std::this_thread::sleep_for(1ms);
    server.stop();
    assert(w.done && w.messages.size() == 3);
    assert(w.messages[0].find("HTTP/1.1 101 Switching Protocols\r\n") == 0);
    assert(w.messages[0].find("Content-Length") == std::string::npos);
    assert(w.messages[1] == *message);
    assert(w.messages[2].find("RTSP/1.0 200 OK\r\nCSeq: 7\r\n") == 0);
}

struct Events final : core::ITcpStream {
    int read(uint8_t*, size_t, int) override { std::this_thread::sleep_for(1ms); return 0; }
    bool writeAll(const uint8_t*, size_t) override { return true; }
    void close() override {}
};

void gates() {
    auto video = std::make_shared<Video>();
    EventChannel events(std::make_unique<Listener>(std::make_unique<Events>()), Bytes(32), 1280, 720);
    allplay::ParkProtocol park(video);
    auto play = request("/play", item("https://example.invalid/recording.mp4"));
    RtspResponse response;
    assert(!park.classic(request("/command"), true, response));
    assert(park.classic(play, true, response) && response.status == 403);
    auto features = serialize(array({str("videoPlayback")}));
    assert(park.begin(parse(features.data(), features.size()), &events, play.verifiedPeer));
    const auto limit = std::chrono::steady_clock::now() + 2s;
    while (!events.controlsGeneration() && std::chrono::steady_clock::now() < limit)
        std::this_thread::sleep_for(1ms);
    assert(events.controlsGeneration());
    assert(park.classic(play, false, response) && response.status == 403);
    play.verifiedPeer.scope = 1;
    assert(park.classic(play, true, response) && response.status == 403);
    play.verifiedPeer.scope = 0;
    play.encrypted = false;
    assert(park.classic(play, true, response) && response.status == 403);
    play.encrypted = true;
    assert(park.classic(play, true, response) && response.status == 200);
    events.stop();
    assert(park.classic(play, true, response) && response.status == 403);
    park.close();
    assert(video->loads == 1 && video->stops == 1 && !video->current.active);
}
} // namespace

int main() {
    direct();
    reverse();
    wireTest();
    gates();
    std::puts("Parked classic controls, reverse resource replies and encrypted HTTP/RTSP passed");
}
