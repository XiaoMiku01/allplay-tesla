#include "airplay/screen_nal.h"
#include <cassert>
#include <vector>

namespace {
using Bytes = std::vector<uint8_t>;
using Codec = core::VideoCodec;

void check(Codec codec, Bytes input, const Bytes& expected, bool key) {
    const auto* data = input.data();
    assert(core::airplay::screen::prepareAnnexB(codec, input) == key);
    assert(input.data() == data && input == expected);
}
} // namespace

int main() {
    // The IDR may follow both SPS and PPS. Check every prefix and the payload.
    check(Codec::H264, {0,0,0,2,0x67,7, 0,0,0,2,0x68,8, 0,0,0,3,0x65,9,10},
                       {0,0,0,1,0x67,7, 0,0,0,1,0x68,8, 0,0,0,1,0x65,9,10}, true);
    check(Codec::H264, {0,0,0,2,0x41,5}, {0,0,0,1,0x41,5}, false);
    for (int type = 15; type <= 22; ++type) {
        const auto header = uint8_t(type << 1);
        check(Codec::HEVC, {0,0,0,2,0x40,1, 0,0,0,2,header,1},
                           {0,0,0,1,0x40,1, 0,0,0,1,header,1}, type >= 16 && type <= 21);
    }

    // No partial rewrite on truncated headers, zero/oversized lengths or a bad last NAL.
    for (const Bytes& b : std::vector<Bytes>{{}, {0}, {0,0,1}, {0,0,0,1}, {0,0,0,0},
            {255,255,255,255,1}, {0,0,0,2,0x65,2,0,0}, {0,0,0,2,0x65,2,0,0,0,6,1}})
        check(Codec::H264, b, b, false);

    for (const Bytes& b : std::vector<Bytes>{{0,0,1,0x65}, {0,0,0,1,0x67,2,0,0,1,0x65}})
        check(Codec::H264, b, b, true);

    // 00 00 01 xx can also be a valid AVCC length. Keep the scan for
    // a second start code if the three-byte Annex B prefix is ambiguous.
    Bytes ambiguous{0,0,1,0x67,0x42,0,0,1,0x65};
    ambiguous.resize(4 + 0x167, 0x55);
    auto output = ambiguous;
    output[2] = 0;
    output[3] = 1;
    check(Codec::H264, ambiguous, output, true);
}
