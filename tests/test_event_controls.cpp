// Check the actual /info and /command plists, then reconnect a memory-only event channel.
#include "airplay/server.h"
#include "bplist/bplist.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

namespace {
using namespace core::airplay;
using namespace core::bplist;
using namespace std::chrono_literals;
using core::MediaKey;

#define CHECK(test) do { if (!(test)) { \
    std::fprintf(stderr, "event control test failed at line %d: %s\n", __LINE__, #test); \
    std::exit(1); } } while (0)

NodePtr decode(const std::vector<uint8_t>& bytes) {
    auto node = parse(bytes.data(), bytes.size());
    CHECK(node && node->type == NodeType::Dict);
    return node;
}

void checkCommands() {
    DeviceInfo info;
    auto root = decode(buildInfoPlist(info));
    const auto side = dictGet(root, "rightHandDrive");
    CHECK(side && side->type == NodeType::Bool && !side->b);
    bool right = true;
    info.readRightHandDrive = [&] { return right; };
    CHECK(boolOf(dictGet(decode(buildInfoPlist(info)), "rightHandDrive")));
    right = false;
    CHECK(!boolOf(dictGet(decode(buildInfoPlist(info)), "rightHandDrive")));

    const auto devices = dictGet(root, "hidDevices");
    CHECK(devices && devices->type == NodeType::Array);
    std::vector<uint16_t> usages;
    for (const auto& device : devices->array) {
        if (strOf(dictGet(device, "uuid")) != "2a2a2a2c") continue;
        const auto descriptor = dataOf(dictGet(device, "hidDescriptor"));
        // Each 0x0a item is a 16-bit usage in the advertised consumer control array.
        for (size_t i = 0; i + 2 < descriptor.size(); ++i) {
            if (descriptor[i] != 0x0a) continue;
            usages.push_back(descriptor[i + 1] | (descriptor[i + 2] << 8));
            i += 2;
        }
    }
    CHECK(!usages.empty() && usages[0] == 0);
    const std::pair<MediaKey, uint16_t> keys[] = {
        {MediaKey::Play, 0xb0}, {MediaKey::Pause, 0xb1}, {MediaKey::PlayPause, 0xcd},
        {MediaKey::NextTrack, 0xb5}, {MediaKey::PreviousTrack, 0xb6}
    };
    for (bool down : {true, false}) {
        for (const auto& key : keys) {
            const auto cmd = decode(serialize(mediaKeyCommand(key.first, down)));
            CHECK(strOf(dictGet(cmd, "type")) == "hidSendReport");
            CHECK(strOf(dictGet(cmd, "uuid")) == "2a2a2a2c");
            const auto report = dataOf(dictGet(cmd, "hidReport"));
            CHECK(report.size() == 1 && report[0] < usages.size());
            CHECK(down ? usages[report[0]] == key.second : report[0] == 0);
        }
        for (auto voice : {MediaKey::Siri, MediaKey::Voice}) {
            const auto cmd = decode(serialize(mediaKeyCommand(voice, down)));
            CHECK(strOf(dictGet(cmd, "type")) == "requestSiri");
            CHECK(uintOf(dictGet(dictGet(cmd, "params"), "siriAction")) == (down ? 2u : 3u));
        }
        CHECK(!mediaKeyCommand(MediaKey::VolumeUp, down));
    }
    for (bool night : {true, false}) {
        const auto cmd = decode(serialize(nightModeCommand(night)));
        CHECK(strOf(dictGet(cmd, "type")) == "setNightMode");
        const auto value = dictGet(dictGet(cmd, "params"), "nightMode");
        CHECK(value && value->type == NodeType::Bool && value->b == night);
    }
}

template<typename Predicate>
void waitFor(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ready()) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}

struct Link {
    std::atomic<int> requested{0}, disconnected{0}, writes{0};
    std::atomic<int> noDelayCalls{0};
    std::atomic<bool> resumeWriter{false};
};

struct Stream final : core::ITcpStream {
    Link& link;
    int id;
    Stream(Link& l, int n) : link(l), id(n) {}
    void enableNoDelay() override { CHECK(++link.noDelayCalls == id); }
    int read(uint8_t*, size_t, int) override {
        CHECK(link.noDelayCalls == id);
        std::this_thread::sleep_for(1ms);
        return id <= link.disconnected ? -1 : 0;
    }
    bool writeAll(const uint8_t*, size_t) override {
        CHECK(link.noDelayCalls == id);
        ++link.writes;
        if (id == 1) waitFor([&] { return link.resumeWriter.load(); });
        return true;
    }
    void close() override { link.disconnected = id; }
};

struct Listener final : core::ITcpListener {
    Link& link;
    int accepted = 0;
    explicit Listener(Link& l) : link(l) {}
    bool start(const std::string&, uint16_t, std::string*) override { return true; }
    std::unique_ptr<core::ITcpStream> accept(int) override {
        if (accepted < link.requested) return std::make_unique<Stream>(link, ++accepted);
        std::this_thread::sleep_for(1ms);
        return {};
    }
    uint16_t port() const override { return 0; }
    void stop() override {}
};

void checkReconnect() {
    Receiver receiver;
    CHECK(!receiver.controlsReady() && !receiver.controlsGeneration());
    CHECK(!receiver.sendMediaKey(MediaKey::Siri, true) && !receiver.setNightMode(true));

    Link link;
    EventChannel channel(std::make_unique<Listener>(link), std::vector<uint8_t>(32), 800, 600);
    const auto cmd = mediaKeyCommand(MediaKey::NextTrack, true);
    CHECK(!channel.controlsGeneration() && !channel.sendCommand(cmd));
    link.requested = 1;
    waitFor([&] { return channel.controlsGeneration() != 0; });
    const auto first = channel.controlsGeneration();
    CHECK(channel.sendCommand(cmd, first));
    waitFor([&] { return link.writes == 1; });
    // Keep a release queued behind the stalled write across a reconnect.
    CHECK(channel.sendCommand(mediaKeyCommand(MediaKey::NextTrack, false), first));
    link.disconnected = 1;
    waitFor([&] { return channel.controlsGeneration() == 0; });
    link.requested = 2;
    waitFor([&] { return channel.controlsGeneration() != 0; });
    const auto second = channel.controlsGeneration();
    CHECK(first != second && !channel.sendCommand(cmd, first));
    CHECK(channel.sendCommand(cmd, second));
    link.resumeWriter = true;
    waitFor([&] { return link.writes >= 2; });
    channel.stop();
    CHECK(link.noDelayCalls == 2);
    CHECK(link.writes == 2 && !channel.controlsGeneration());
}
} // namespace

int main() {
    checkCommands();
    checkReconnect();
    return 0;
}
