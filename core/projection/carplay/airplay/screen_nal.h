#pragma once

#include "port/media.h"

namespace core::airplay::screen {

inline bool randomAccess(core::VideoCodec codec, uint8_t header)
{
    if (codec == core::VideoCodec::H264) return (header & 0x1f) == 5;
    const int type = (header >> 1) & 0x3f;
    return type >= 16 && type <= 21; // HEVC IRAP
}

// Existing Annex B and malformed length prefixes pass through unchanged.
// A start code can have three or four bytes. Inspect every NAL, including
// an IDR after inline SPS/PPS, without reading past a trailing start code.
inline bool scanAnnexB(core::VideoCodec codec, const std::vector<uint8_t>& p)
{
    for (size_t i = 0; i + 3 < p.size(); ++i) {
        if (p[i] || p[i+1] || p[i+2] != 1) continue;
        if (randomAccess(codec, p[i+3])) return true;
        i += 3;
    }
    return false;
}

// Convert the owned AVCC access unit in place and return its keyframe flag.
// Walk lengths first: a bad final NAL must leave even the first prefix intact.
inline bool prepareAnnexB(core::VideoCodec codec, std::vector<uint8_t>& p)
{
    const auto lengthAt = [&](size_t i) {
        return (uint32_t(p[i]) << 24) | (uint32_t(p[i+1]) << 16) |
               (uint32_t(p[i+2]) << 8) | uint32_t(p[i+3]);
    };
    // Keep the upstream four-byte start-code convention. 00 00 01 xx
    // can also mean a valid AVCC NAL of length 256..511.
    if (p.size() >= 4 && lengthAt(0) == 1) return scanAnnexB(codec, p);
    // A three-byte Annex B start code can accidentally pass the AVCC
    // length checks. Preserve the original scan after rewriting in that case.
    const bool ambiguous = p.size() >= 4 && (lengthAt(0) >> 8) == 1;
    bool key = false;
    for (size_t i = 0; i < p.size();) {
        if (p.size() - i < 4) return scanAnnexB(codec, p);
        const size_t n = lengthAt(i);
        if (!n || n > p.size() - i - 4) return scanAnnexB(codec, p);
        key |= randomAccess(codec, p[i+4]);
        i += 4 + n;
    }
    for (size_t i = 0; i < p.size();) {
        const size_t n = lengthAt(i);
        p[i] = p[i+1] = p[i+2] = 0;
        p[i+3] = 1;
        i += 4 + n;
    }
    return ambiguous ? scanAnnexB(codec, p) : key;
}

} // namespace core::airplay::screen
