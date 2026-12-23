#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace allplay {

// Diagnostics only. A missing CSeq can never identify an outstanding command.
// Keep common codes individually, even during a burst of touch replies.
struct UnsequencedReplies {
    struct Bucket { unsigned code = 0; uint64_t count = 0; };
    std::array<Bucket, 12> buckets{};
    unsigned used = 0;
    uint64_t rtsp = 0, http = 0, other = 0;

    static unsigned parseStatus(std::string_view token) {
        if (token.size() != 3 || token.front() == '0' ||
            token.find_first_not_of("0123456789") != token.npos) return 0;
        return unsigned((token[0] - '0') * 100 + (token[1] - '0') * 10 + token[2] - '0');
    }

    static std::string label(unsigned code) {
        return code ? std::to_string(code) : "invalid";
    }

    // True only on the first sighting of a code in this interval.
    bool record(unsigned code, bool isHttp) {
        if (isHttp) ++http;
        else ++rtsp;
        for (unsigned i = 0; i < used; ++i) {
            if (buckets[i].code != code) continue;
            ++buckets[i].count;
            return false;
        }
        if (used == buckets.size()) { ++other; return false; }
        buckets[used++] = {code, 1};
        return true;
    }

    std::string summary() const {
        std::string result = " no_cseq_status=";
        if (!used) result += '-';
        for (unsigned i = 0; i < used; ++i) {
            if (i) result += ',';
            result += label(buckets[i].code) + "x" + std::to_string(buckets[i].count);
        }
        if (other) result += ",otherx" + std::to_string(other);
        return result + " no_cseq_rtsp=" + std::to_string(rtsp) + " no_cseq_http=" + std::to_string(http);
    }
};

} // namespace allplay
