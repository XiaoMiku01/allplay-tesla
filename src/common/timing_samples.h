#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace allplay {

// Microseconds in, p50/p95/max milliseconds out. For unusually busy windows
// retain the newest N samples for percentiles and the maximum over all samples.
template<std::size_t N = 512>
struct TimingSamples {
    static_assert(N > 0);
    std::array<int64_t, N> samples{};
    std::size_t count = 0;
    int64_t maximum = 0;

    void add(int64_t us) {
        if (us < 0) return;
        samples[count++ % N] = us;
        maximum = std::max(maximum, us);
    }

    void clear() { count = 0; maximum = 0; }

    std::string format() const {
        if (!count) return "-";
        const std::size_t n = std::min(count, N);
        std::array<int64_t, N> sorted;
        std::copy_n(samples.begin(), n, sorted.begin());
        std::sort(sorted.begin(), sorted.begin() + n);
        char text[80];
        std::snprintf(text, sizeof text, "%.2f/%.2f/%.2f",
                      sorted[(n-1)/2] / 1000.0, sorted[(95*n-1)/100] / 1000.0,
                      maximum / 1000.0);
        return text;
    }
};

} // namespace allplay
