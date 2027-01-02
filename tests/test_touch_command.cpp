#include "airplay/touch_command.h"
#include <array>
#include <cassert>
#include <string>

int main() {
    namespace touch = core::airplay::touch;
    namespace plist = core::bplist;
    const touch::CommandTemplate packet;
    assert(packet.valid());

    // Both slots retain their IDs, even when the first contact has lifted.
    auto check = [&](const std::vector<core::airplay::TouchPoint>& contacts,
                     const touch::Report& expected) {
        auto report = touch::encode(contacts, 1920, 1080);
        assert(report == expected);
        const auto body = plist::serialize(plist::dict({
            {"type", plist::str("hidSendReport")}, {"uuid", plist::str("2a2a2a2a")},
            {"hidReport", plist::data({expected.begin(), expected.end()})}
        }));
        assert(plist::serialize(touch::command(report)) == body);
        for (auto seq : std::array<uint64_t, 7>{0, 9, 10, 99, 100, 1ULL << 32, UINT64_MAX}) {
            const std::string header = "POST /command RTSP/1.0\r\n"
                "Content-Type: application/x-apple-binary-plist\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nCSeq: " + std::to_string(seq) + "\r\n\r\n";
            std::vector<uint8_t> wire(header.begin(), header.end());
            wire.insert(wire.end(), body.begin(), body.end());
            assert(packet.build(report, seq) == wire);
        }
    };
    check({}, {0,0,0,0,0,0, 1,0,0,0,0,0});
    check({{.5f,.25f,true}}, {0,1,192,3,14,1, 1,0,0,0,0,0});
    check({{1,0,false}, {.25f,.5f,true}}, {0,0,128,7,0,0, 1,1,224,1,28,2});
    check({{0,0,true}, {1,1,true}, {.5f,.5f,true}}, {0,1,0,0,0,0, 1,1,128,7,56,4});
}
