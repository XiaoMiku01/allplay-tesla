#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace allplay {
// S16 interleaved at the vehicle mixer's 48 kHz. All producer calls
// return without waiting for the audio device or the media route.
class ParkAudio {
    struct State;
    std::unique_ptr<State> state;
public:
    ParkAudio();
    ~ParkAudio();
    void permitUntil(uint64_t monotonicMs);
    bool write(const int16_t* samples, size_t frames);
    void clear();
};
}
