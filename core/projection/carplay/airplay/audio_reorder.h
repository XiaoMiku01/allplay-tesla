#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace core::airplay {

class AudioReorder {
    struct Pkt { std::vector<uint8_t> payload; uint32_t sample; };
    std::map<uint64_t, Pkt> pending_;
    uint64_t nextSeq_ = 0;
    uint16_t lastRaw_ = 0;
    uint64_t lastExt_ = 0;
    bool haveSeq_ = false;

public:
    // The callback consumes the payload synchronously. Only packets waiting for a gap
    // need to outlive the input buffer and own a copy.
    template<class Consume>
    void deliver(const uint8_t* payload, size_t len, uint32_t sample, uint16_t seq, Consume&& consume) {
        if (!haveSeq_) {
            haveSeq_ = true;
            nextSeq_ = lastExt_ = seq;
        } else {
            // Signed delta covers wraparound and short out-of-order runs.
            lastExt_ += int16_t(uint16_t(seq - lastRaw_));
        }
        lastRaw_ = seq;
        if (lastExt_ < nextSeq_) return;
        if (lastExt_ == nextSeq_) {
            consume(payload, len, sample);
            ++nextSeq_;
        } else {
            pending_[lastExt_] = Pkt{std::vector<uint8_t>(payload, payload + len), sample};
        }

        // Skip a gap only when the jitter buffer fills, then drain consecutive packets.
        constexpr size_t kMaxJitter = 8;
        while (!pending_.empty() && (pending_.begin()->first == nextSeq_ || pending_.size() > kMaxJitter)) {
            auto it = pending_.begin();
            consume(it->second.payload.data(), it->second.payload.size(), it->second.sample);
            nextSeq_ = it->first + 1;
            pending_.erase(it);
        }
    }
};

} // namespace core::airplay
