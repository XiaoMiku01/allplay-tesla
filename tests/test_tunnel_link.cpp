#include "iap2/link.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "iAP2 tunnel link failed at line %d: %s\n", __LINE__, #condition); \
    std::abort(); \
} } while (false)

namespace {
using core::iap2::LinkConfig;
using core::iap2::LinkEngine;
using Bytes = std::vector<uint8_t>;
const Bytes marker{0xff, 0x55, 2, 0, 0xee, 0x10};
const Bytes tunnelSyn{1, 4, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 10, 0, 2, 11, 2, 1, 12, 1, 2};
const Bytes startIdentification{0x40, 0x40, 0, 6, 0x1d, 0};

uint8_t checksum(const Bytes& bytes) {
    uint8_t result = 0;
    for (auto byte : bytes) result -= byte;
    return result;
}

Bytes frame(uint8_t control, uint8_t seq, uint8_t ack, uint8_t session, const Bytes& data = {}) {
    const size_t n = data.empty() ? 9 : 10 + data.size();
    Bytes bytes{0xff, 0x5a, uint8_t(n >> 8), uint8_t(n), control, seq, ack, session};
    bytes.push_back(checksum(bytes));
    if (!data.empty()) {
        bytes.insert(bytes.end(), data.begin(), data.end());
        bytes.push_back(checksum(data));
    }
    return bytes;
}

Bytes drain(LinkEngine& link) {
    Bytes out;
    link.takeOutput(&out);
    return out;
}

void feed(LinkEngine& link, const Bytes& bytes, uint64_t now = 600) {
    for (const auto& b : bytes) link.feed(&b, 1, now);
}

void testRfcommUnchanged() {
    LinkEngine bt;
    bt.start(0);
    CHECK(drain(bt) == marker);
    bt.tick(500);
    CHECK(drain(bt).empty());
    feed(bt, marker);
    const Bytes rfcommSyn{1, 30, 0xff, 0xff, 0x0f, 0xa0, 1, 0xf4, 4, 3, 10, 0, 1, 11, 2, 1, 12, 1, 2};
    CHECK(drain(bt) == frame(0x80, 99, 0, 0, rfcommSyn));
}

void testTunnel() {
    LinkEngine link(LinkConfig::forProjectionTunnel());
    link.start(0);
    const Bytes syn = frame(0x80, 99, 0, 0, tunnelSyn);
    Bytes first = marker;
    first.insert(first.end(), syn.begin(), syn.end());
    CHECK(drain(link) == first);
    link.tick(500);
    CHECK(drain(link) == syn);
    feed(link, marker);
    const Bytes reply = frame(0xc0, 255, 99, 0, tunnelSyn);
    const Bytes ack = frame(0x40, 99, 255, 0);
    feed(link, reply);
    CHECK(link.ready() && drain(link) == ack);
    feed(link, reply);
    CHECK(drain(link) == ack);
    Bytes modified = tunnelSyn;
    modified[1] = 1;
    feed(link, frame(0xc0, 255, 99, 0, modified));
    feed(link, frame(0xc0, 254, 99, 0, tunnelSyn));
    feed(link, frame(0x80, 255, 0, 0, tunnelSyn));
    CHECK(drain(link).empty());

    // The peer sequence wraps. No standalone ACK for in-order zero-ACK data.
    feed(link, frame(0x40, 0, 99, 10, startIdentification));
    Bytes control;
    CHECK(link.nextControl(&control) && control == startIdentification);
    feed(link, reply);
    CHECK(drain(link).empty());
    // Out-of-order file data must consume its sequence but never enter CSM.
    feed(link, frame(0x40, 2, 99, 12, {0xf1}));
    CHECK(drain(link) == frame(0x40, 99, 0, 0));
    feed(link, frame(0, 1, 0, 10, {0x01}));
    CHECK(link.nextControl(&control) && control == Bytes{1});
    CHECK(!link.nextControl(&control));
    // A stale piggyback ACK must not exhaust the four-frame transmit window.
    for (int i = 0; i < 270; ++i) {
        feed(link, frame(0x40, uint8_t(3 + i), 99, 11, {0xea}));
        CHECK(!link.nextControl(&control));
        CHECK(link.sendControl({0x20}, 600));
        CHECK(drain(link) == frame(0x40, uint8_t(100 + i), uint8_t(3 + i), 10, {0x20}));
    }
    link.tick(10000);
    CHECK(link.ready() && link.outputDrained());
}

void testPeerRequestsAcks() {
    LinkEngine link(LinkConfig::forProjectionTunnel());
    link.start(0);
    drain(link);
    Bytes peer = tunnelSyn;
    peer[7] = 50;  // ACK timeout, ms
    peer[9] = 3;
    feed(link, frame(0xc0, 1, 99, 0, peer));
    CHECK(drain(link) == frame(0x40, 99, 1, 0));
    feed(link, frame(0x40, 2, 99, 10, {1}));
    link.tick(649);
    CHECK(drain(link).empty());
    link.tick(650);
    CHECK(drain(link) == frame(0x40, 99, 2, 0));
    feed(link, frame(0x40, 3, 99, 10, {2}), 660);
    CHECK(link.sendControl({3}, 670));
    CHECK(drain(link) == frame(0x40, 100, 3, 10, {3}));
    link.tick(710);
    CHECK(drain(link).empty());
}
}  // namespace

int main() {
    testRfcommUnchanged();
    testTunnel();
    testPeerRequestsAcks();
    std::puts("iAP2 tunnel link tests passed");
    return 0;
}
