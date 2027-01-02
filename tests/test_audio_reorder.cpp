#include "airplay/audio_reorder.h"
#include "audio_output.h"
#include <cassert>
#include <vector>

int main() {
    core::airplay::AudioReorder reorder;
    std::vector<uint32_t> stamps;
    uint8_t input[2]{};
    auto send = [&](uint16_t seq, uint32_t sample, bool ordered = false) {
        input[0] = uint8_t(sample);
        input[1] = uint8_t(sample >> 8);
        reorder.deliver(input, sizeof input, sample, seq,
            [&](const uint8_t* data, size_t len, uint32_t stamp) {
                assert(len == 2 && data[0] == uint8_t(stamp) && data[1] == uint8_t(stamp >> 8));
                // Ordered inputs are borrowed. Pending payloads must survive input reuse.
                assert((data == input) == (ordered && stamp == sample));
                stamps.push_back(stamp);
            });
    };

    send(65534, 1, true);
    send(0, 2);       // Arrives before 65535.
    send(0, 3);       // Replace an undelivered duplicate.
    assert((stamps == std::vector<uint32_t>{1}));
    send(65535, 4, true);   // Fill the gap across wraparound.
    send(65535, 5);   // Already delivered.
    assert((stamps == std::vector<uint32_t>{1, 4, 3}));
    for (int i = 2; i <= 9; ++i) send(i, i + 100);
    assert(stamps.size() == 3); // Eight pending, no gap skip yet.
    send(10, 110);    // This packet also came out of the reorder queue.
    send(1, 111);     // Too late after skipping the gap.
    send(11, 112, true);
    assert(stamps.size() == 13 && stamps.back() == 112);
    for (int i = 2; i <= 10; ++i) assert(stamps[i + 1] == uint32_t(i + 100));

    using allplay::audioPrebufferReady;
    assert(audioPrebufferReady(true, true, 18, 18 * 1024));
    assert(!audioPrebufferReady(true, true, 17, 19000)); // Resampled 44.1 kHz.
    assert(!audioPrebufferReady(true, true, 18, 18 * 1024 - 1));
    assert(!audioPrebufferReady(true, false, 36, 36 * 1024)); // After an underrun.
    for (bool first : {true, false}) {
        assert(!audioPrebufferReady(false, first, 4, 3839));
        assert(audioPrebufferReady(false, first, 4, 3840));
    }
}
