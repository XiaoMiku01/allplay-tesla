#include "airplay/session.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <future>
#include <string_view>
#include <thread>

namespace {
using namespace core::airplay;
using namespace core::bplist;
using namespace std::chrono_literals;
using Status = core::IVideoOutput::HevcStatus;

struct Screen final : core::IVideoOutput {
    Status status = Status::Available;
    HevcStatus hevcStatus() const override { return status; }
    void configure(core::VideoCodec, int, int, const std::vector<uint8_t>&) override {}
    bool feedAnnexB(const uint8_t*, size_t) override { return true; }
    void reset() override {}
    void flush() override {}
};

RtspResponse request(Session& s, const char* method, const char* uri, const Ptr& body = {}) {
    RtspRequest req;
    req.method = method;
    req.uri = uri;
    if (body) req.body = serialize(body);
    auto response = s.handle(req);
    assert(response.status == 200);
    return response;
}

bool offersHevc(Session& s) {
    const auto bytes = request(s, "GET", "/info").body;
    const auto info = parse(bytes.data(), bytes.size());
    assert(info && !dictGet(info, "videoPlaybackInfo"));
    const auto hevc = dictGet(info, "hevcInfo");
    assert(!hevc || hevc->type == NodeType::Dict);
    return bool(hevc);
}

bool setup(Session& s, bool phoneHevc) {
    std::vector<Ptr> features{str("viewAreas")};
    if (phoneHevc) features.push_back(str("hevc"));
    const auto bytes = request(s, "SETUP", "/", dict({{"features", array(features)}})).body;
    const auto enabled = dictGet(parse(bytes.data(), bytes.size()), "enabledFeatures");
    assert(enabled && enabled->type == NodeType::Array && s.phoneSupportsViewAreas());
    return std::any_of(enabled->array.begin(), enabled->array.end(),
                       [](const auto& entry) { return strOf(entry) == "hevc"; });
}

// Pipeline another request so normal end-of-input cannot masquerade as an
// intentional disconnect after the first successful feedback response.
struct Connection final : core::ITcpStream {
    std::string_view input = "POST /feedback RTSP/1.0\r\nCSeq: 1\r\n\r\n"
                             "OPTIONS / RTSP/1.0\r\nCSeq: 2\r\n\r\n";
    std::string& reply;
    explicit Connection(std::string& out) : reply(out) {}
    int read(uint8_t* out, size_t n, int) override {
        if (input.empty()) return -1;
        n = std::min(n, input.size());
        std::copy_n(input.begin(), n, out);
        input.remove_prefix(n);
        return int(n);
    }
    bool writeAll(const uint8_t* data, size_t n) override {
        reply.append(reinterpret_cast<const char*>(data), n);
        return true;
    }
    void close() override {}
};

struct Listener final : core::ITcpListener {
    std::unique_ptr<core::ITcpStream> phone;
    explicit Listener(std::string& reply) : phone(std::make_unique<Connection>(reply)) {}
    bool start(const std::string&, uint16_t, std::string*) override { return true; }
    std::unique_ptr<core::ITcpStream> accept(int) override {
        if (!phone) std::this_thread::sleep_for(1ms);
        return std::move(phone);
    }
    uint16_t port() const override { return 1; }
    void stop() override {}
};

void checkDisconnect(Session& s) {
    std::string reply;
    std::promise<void> disconnected;
    auto done = disconnected.get_future();
    RtspServer server;
    server.setOnDisconnect([&] {
        s.markDisconnected();
        disconnected.set_value();
    });
    server.start(std::make_unique<Listener>(reply), [&](const auto& req) { return s.handle(req); });
    assert(done.wait_for(3s) == std::future_status::ready);
    server.stop();
    assert(!s.sessionActive());
    assert(reply.find("RTSP/1.0 200 OK\r\nCSeq: 1\r\n") == 0);
    assert(reply.find("\r\nConnection: close\r\n") != reply.npos);
    assert(reply.find("CSeq: 2") == reply.npos);
}
} // namespace

int main() {
    DeviceInfo info;
    SessionConfig cfg;
    Screen screen;
    cfg.info = &info;
    cfg.video = &screen;
    Session s(cfg);
    auto feedback = [&] { return request(s, "POST", "/feedback").header("Connection"); };

    screen.status = Status::Unavailable;
    assert(!offersHevc(s) && !setup(s, true) && !offersHevc(s));
    assert(feedback().empty());
    s.markDisconnected();
    screen.status = Status::Available;
    assert(offersHevc(s) && !setup(s, false) && !offersHevc(s));
    s.markDisconnected();

    assert(offersHevc(s) && setup(s, true) && offersHevc(s));
    request(s, "RECORD", "/");
    assert(s.sessionActive() && feedback().empty());
    screen.status = Status::RetryH264;
    checkDisconnect(s);
    assert(!offersHevc(s) && !setup(s, true) && !offersHevc(s));
    assert(feedback().empty()); // no reconnect loop on the next AVC session

    // A fresh receiver can negotiate HEVC again. A second feedback arriving
    // before teardown must not trigger another close.
    Screen restarted;
    cfg.video = &restarted;
    Session fresh(cfg);
    assert(offersHevc(fresh) && setup(fresh, true));
    restarted.status = Status::RetryH264;
    assert(request(fresh, "POST", "/feedback").header("Connection") == "close");
    assert(request(fresh, "POST", "/feedback").header("Connection").empty());
}
