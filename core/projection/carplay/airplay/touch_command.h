#pragma once

#include "airplay/event_channel.h"
#include "bplist/bplist.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>

namespace core::airplay::touch {
using Report = std::array<uint8_t, 12>;

/// HID report: 2 contacts x 6 bytes (slot | down | x u16le | y u16le), per the AirPlay HID touchReport format.
inline Report encode(const std::vector<TouchPoint>& contacts, int width, int height)
{
    Report r{};
    for (int slot = 0; slot < 2; ++slot) {
        const size_t off = size_t(slot) * 6;
        r[off] = uint8_t(slot);
        if (size_t(slot) >= contacts.size()) continue;
        const auto& c = contacts[slot];
        const uint16_t x = uint16_t(c.x * float(width));
        const uint16_t y = uint16_t(c.y * float(height));
        r[off + 1] = c.down ? 0x01 : 0x00;
        r[off + 2] = uint8_t(x & 0xff);
        r[off + 3] = uint8_t((x >> 8) & 0xff);
        r[off + 4] = uint8_t(y & 0xff);
        r[off + 5] = uint8_t((y >> 8) & 0xff);
    }
    return r;
}

inline bplist::Ptr command(const Report& report)
{
    return bplist::dict({
        {"type",      bplist::str("hidSendReport")},
        {"uuid",      bplist::str("2a2a2a2a")},
        {"hidReport", bplist::data({report.begin(), report.end()})},
    });
}

// Only CSeq and the two contacts vary. Derive the binary layout from the
// normal writer and decline caching unless one substitution reproduces it.
class CommandTemplate {
    std::string prefix;
    std::vector<uint8_t> body;
    size_t offset = 0;
public:
    CommandTemplate()
    {
        body = bplist::serialize(command({}));
        Report marker{};
        for (size_t i = 0; i < marker.size(); ++i) marker[i] = uint8_t(i + 1);
        const auto probe = bplist::serialize(command(marker));
        if (body.size() != probe.size()) return;
        auto pos = std::mismatch(body.begin(), body.end(), probe.begin()).first;
        if (size_t(body.end() - pos) < marker.size()) return;
        offset = size_t(pos - body.begin());
        std::copy(marker.begin(), marker.end(), pos);
        if (body != probe) return;
        prefix = "POST /command RTSP/1.0\r\n"
                 "Content-Type: application/x-apple-binary-plist\r\n"
                 "Content-Length: " + std::to_string(body.size()) + "\r\nCSeq: ";
    }

    bool valid() const { return !prefix.empty(); }

    std::vector<uint8_t> build(const Report& report, uint64_t cseq) const
    {
        char digits[20]; // UINT64_MAX fits in 20 decimal digits.
        const auto n = size_t(std::to_chars(digits, digits + sizeof digits, cseq).ptr - digits);
        const auto header = prefix.size() + n + 4;
        std::vector<uint8_t> wire(header + body.size());
        auto* out = wire.data();
        std::memcpy(out, prefix.data(), prefix.size());
        std::memcpy(out + prefix.size(), digits, n);
        std::memcpy(out + header - 4, "\r\n\r\n", 4);
        std::memcpy(out + header, body.data(), body.size());
        std::memcpy(out + header + offset, report.data(), report.size());
        return wire;
    }
};
}  // namespace core::airplay::touch
