#include "route_guidance.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "RGI test line %d: %s\n", \
    __LINE__, #expr); std::abort(); } } while (false)

namespace {
using R = allplay::RouteGuidance;
using core::iap2::Params;

struct Probe {
    std::string log;
    R r;
    uint64_t t = 500;
    explicit Probe(bool projection = true)
        : r(projection, [this](const std::string& line) { log += line + "\n"; }) {}
    void start() { r.reset(t++, true); r.subscribed(t++); }
    bool has(const char* needle) const { return log.find(needle) != log.npos; }
    size_t count(std::string_view needle) const {
        size_t n = 0;
        for (size_t pos = 0; (pos = log.find(needle, pos)) != log.npos; pos += needle.size()) ++n;
        return n;
    }
    void send(uint16_t id, const Params& p) { r.receive(id, p.encode(), t++); }
    void plan(unsigned count, unsigned state = 1, const char* source = "高德地图") {
        send(R::state, Params().u16(0, 42).u8(1, state).str(3, "PrivateRoad")
             .str(4, "PrivateDestination").bytes(6, {0,0,0,0,0,0,1,2}).u32(7, 9876)
             .u32(10, 730).u16List(13, {0,1}).u16(14, count).u8(15, 0)
             .str(19, source).u8(20, 1));
    }
    void turn(unsigned index, unsigned meters) {
        send(R::maneuver, Params().u16(0, 42).u16(1, index).str(2, "PrivateInstruction")
             .u8(3, 7).str(4, "PrivateSideRoad").u32(5, meters).u16(10, 90)
             .u16(10, 180).u16(11, 0xffa6).str(13, "PrivateExit"));
    }
    void settle() { t += 2100; r.tick(t); }
};

// CTest rejects any [RGI] output from either default production link.
void silentLink(bool projection) {
    R link(projection);
    link.reset(0, true);
    link.waiting(1, false);
    link.subscribed(2);
    CHECK(link.active());
    link.receive(R::state, Params().u16(0, 42).str(4, "PrivateDestination")
                 .str(19, "高德地图").encode(), 3);
    link.receive(R::maneuver, Params().u16(1, 0).str(2, "PrivateTurn").encode(), 4);
    link.receive(R::lanes, Params().u16(1, 1).str(3, "PrivateLane").encode(), 5);
    link.receive(R::state, {0, 0}, 6);
    link.tick(16000);
    link.reset(16001, false);
    CHECK(!link.active());
}

void revisions() {
    Probe p;
    p.start();
    p.plan(3);
    CHECK(p.has("app=AMap supports=1 state=1"));
    CHECK(p.has("current=0,1 total=3 visible=0"));
    CHECK(p.has("remaining_m=9876 remaining_s=258 next_m=730"));
    p.turn(2, 300);
    p.turn(2, 300);
    p.turn(0, 100);
    p.turn(1, 200);
    p.settle();
    CHECK(p.has("angle=-90"));
    CHECK(p.has("burst=1 indices=3/3 all_indices=1 compared=0 changed=0 repeats=1"));
    p.send(R::state, Params().u16List(13, {1,2}).u32(10, 200));
    CHECK(!p.has("boundary"));
    p.send(R::state, Params().u8(1, 5));
    p.plan(3);
    p.turn(0, 100);
    p.turn(1, 340);
    p.turn(2, 300);
    p.settle();
    CHECK(p.has("boundary reason=state5"));
    CHECK(p.has("burst=2 indices=3/3 all_indices=1 compared=3 changed=1"));
    // Same index count but a hole. Distance/ETA alone must not count as a new route.
    p.turn(0, 100); p.turn(1, 340); p.turn(3, 100);
    p.settle();
    CHECK(p.has("burst=3 indices=3/3 all_indices=0"));
    p.plan(2);
    p.turn(0, 200);
    p.settle();
    CHECK(p.has("boundary reason=count") && p.has("indices=1/2 all_indices=0"));
    p.send(R::state, Params().u8(1, 0));
    p.r.finish(p.t);
    CHECK(p.has("boundary reason=state0"));
    CHECK(p.has("PrivateDestination") && p.has("PrivateInstruction"));
}

void fullTrace(bool projection) {
    Probe p(projection);
    p.start();
    // Source can follow the names in the same packet. Preserve every byte including the NUL.
    p.send(R::state, Params().u16(0, 42).str(3, "学院路").str(4, "车站\"A\"\\东\n[RGI]\r\t出口")
           .str(8, "9.8公里").str(11, "80米").str(19, "高德地图").bytes(99, {0, 255, 1}));
    CHECK(p.has(projection ? "link=projection " : "link=bt "));
    CHECK(p.has("frame=0x5201 seq=") && p.count("tlv=0x5201 seq=") == 7);
    CHECK(p.has("path=0 id=0 len=2 hex=002a"));
    CHECK(p.has("path=1 id=3 len=10 hex=e5ada6e999a2e8b7af00"));
    CHECK(p.has("text=\"学院路\"") && p.has("text=\"高德地图\""));
    CHECK(p.has(R"(text="车站\"A\"\\东\n[RGI]\r\t出口")"));
    CHECK(!p.has("\n[RGI]\r") && !p.has("\r") && !p.has("\t"));
    CHECK(p.has("text=\"9.8公里\"") && p.has("text=\"80米\""));
    CHECK(p.has("path=6 id=99 len=3 hex=00ff01"));

    // Identical keys, duplicate turns and repeated groups must survive even within one second.
    p.log.clear();
    for (unsigned i = 0; i < 8; ++i) {
        p.send(R::state, Params().u8(1, 1).u32(10, 80 - i));
        p.turn(0, 80);
        p.send(R::lanes, Params().u16(0, 42).u16(1, 7).group(2, Params().u16(0, 2))
               .group(2, Params().u16(0, 1)).str(3, "靠右行驶"));
    }
    CHECK(p.count("rx=0x5201 ") == 8 && p.count("frame=0x5201 ") == 8);
    CHECK(p.count("rx=0x5202 ") == 8 && p.count("frame=0x5202 ") == 8);
    CHECK(p.count("rx=0x5204 ") == 8 && p.count("frame=0x5204 ") == 8);
    CHECK(p.count("tlv=0x5201 ") == 16 && p.has("next_m=73 "));
    CHECK(p.count("text=\"PrivateInstruction\"") == 8);
    CHECK(p.count("text=\"PrivateSideRoad\"") == 8 && p.count("text=\"PrivateExit\"") == 8);
    CHECK(p.count("path=6 id=10 len=2 hex=005a") == 8);
    CHECK(p.count("path=7 id=10 len=2 hex=00b4") == 8);
    CHECK(p.count("path=2.0 id=0 len=2 hex=0002") == 8);
    CHECK(p.count("path=3.0 id=0 len=2 hex=0001") == 8);
    CHECK(p.count("text=\"靠右行驶\"") == 8);
    // Neither the old extension summary limit nor the summary's cursor limit can cut off TLVs.
    Params extra;
    extra.u16List(13, {0, 1, 2, 3, 4, 5, 6, 7, 8, 65535});
    for (uint16_t id = 100; id < 130; ++id) extra.u16(id, id);
    p.send(R::state, extra);
    CHECK(p.has("path=0 id=13 len=20 hex=000000010002000300040005000600070008ffff"));
    CHECK(p.has("path=30 id=129 len=2 hex=0081"));
    p.r.receive(R::state, {0, 5, 0, 1, 5, 0, 0}, p.t++);
    CHECK(p.has("raw_hex=00050001050000"));

    // The switch packet itself and subsequent deltas belong to the new provider.
    p.log.clear();
    p.plan(2, 1, "Maps");
    p.turn(1, 30);
    CHECK(p.has("app=Maps") && !p.has("Private") && !p.has(" hex="));
    // A foreign display or invalid status must never change the source of future deltas.
    p.send(R::state, Params().u16(0, 43).str(19, "高德地图"));
    p.log.clear();
    p.turn(2, 20);
    CHECK(p.has("rx=0x5202 ") && !p.has("Private") && !p.has(" hex="));
    p.plan(1);
    CHECK(p.has("PrivateDestination"));
    p.send(R::state, Params().u8(14, 1).str(19, "Maps"));
    p.log.clear();
    p.turn(0, 10);
    CHECK(p.has("text=\"PrivateInstruction\""));
    p.start();
    p.log.clear();
    p.turn(0, 10);
    CHECK(p.has("rx=0x5202 ") && !p.has("Private") && !p.has(" hex="));
}

void extensionsAndBadFrames() {
    Probe p;
    p.plan(3);
    CHECK(p.log.empty());
    p.start();
    p.send(R::state, Params().u16(0, 43).u16(14, 72)); // different display
    p.send(R::state, Params().u8(1, 1).u8(14, 2));
    p.send(R::state, Params().u16(14, 10).bytes(13, {0,0,1}));
    p.send(R::state, Params().u16(14, 1).u16(14, 2));
    p.send(R::maneuver, Params().str(2, "PrivateNoIndex"));
    p.send(R::maneuver, Params().u16(1, 0).u8(5, 45));
    p.send(R::lanes, Params().u16(1, 7).bytes(2, {0,20,0,1}));
    p.r.receive(R::state, {0,5,0,1,5,0,0}, p.t++);
    CHECK(!p.has("boundary") && !p.has("rx=0x52"));
    p.t += 15001;
    p.r.tick(p.t);
    CHECK(p.has("no_updates_after_15s"));
    p.turn(0, 100);
    p.turn(1, 200);
    p.plan(2, 1, "Maps"); // total may follow the maneuver burst
    p.settle();
    CHECK(p.has("indices=2/2 all_indices=1"));
    p.send(R::lanes, Params().u16(0,42).u16(1,7).group(2, Params().u16(0,2))
           .group(2,Params().u16(0,1)).str(3,"PrivateLane"));
    CHECK(p.has("rx=0x5204 index=7 groups=2"));
    for (int i = 0; i < 6; ++i)
        p.send(R::state, Params().u8(1,1).str(19,"PrivateApp\n[RGI]").u16(99,18));
    p.send(R::state, Params().u8(1,1).bytes(78, std::vector<uint8_t>(4000, 0xab)));
    p.r.receive(0x52fe, {1,2,3}, p.t++);
    p.r.finish(p.t);
    CHECK(p.has("extension msg=0x5201") && p.has("99/2") && p.has("78/4000"));
    CHECK(p.has("invalid=8 extensions=8"));
    CHECK(!p.has("Private") && !p.has("abababab"));
    p.log.clear();
    p.start();
    p.plan(1);
    CHECK(p.has("burst=0 indices=0/1") && !p.has("boundary"));
    p.r.reset(p.t, false);
    CHECK(!p.r.active() && p.has("fallback"));
}

void capacity() {
    Probe p;
    p.start();
    p.plan(R::capacity);
    for (unsigned i = 0; i < R::capacity; ++i) p.turn(i, 100 + i);
    p.settle();
    CHECK(p.has("indices=512/512 all_indices=1"));
    CHECK(p.count("rx=0x5202 ") == R::capacity);
    CHECK(p.count("frame=0x5202 ") == R::capacity);
    p.log.clear();
    p.plan(513);
    for (unsigned i = 0; i < 513; ++i) p.turn(i, 200 + i);
    p.settle();
    CHECK(p.has("indices=512/513 all_indices=0"));
    CHECK(p.count("frame=0x5202 ") == 513 && p.has("path=1 id=1 len=2 hex=0200"));
}
} // namespace

int main() {
    silentLink(false);
    silentLink(true);
    revisions();
    fullTrace(false);
    fullTrace(true);
    extensionsAndBadFrames();
    capacity();
    std::puts("PASS RouteGuidance subscriptions and in-memory diagnostics");
}
