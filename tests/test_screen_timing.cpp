#include "screen_timing.h"

#include <cstdio>

#define CHECK(expr) do { \
    if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } \
} while (0)

int main() {
    allplay::TimingSamples<20> samples;
    samples.add(-1);
    CHECK(samples.format() == "-");
    for (int i = 20; i > 0; --i) samples.add(i * 1000);
    CHECK(samples.format() == "10.00/19.00/20.00");
    samples.add(0);
    CHECK(samples.format() == "9.00/18.00/20.00");
    samples.clear();
    CHECK(samples.count == 0 && samples.maximum == 0 && samples.format() == "-");

    allplay::ScreenTiming t;
    // Stable 60 Hz sender, with a slow first decode and a catch-up burst.
    t.frame(7000, 8000, 10000, 1000000, 8192, true);
    t.delivered(10250, 30250);
    t.frame(30250, 31500, 40000, 1016667, 4096, false);
    t.delivered(40400, 41400);
    t.frame(41400, 41600, 43333, 1033333, 1024, false);
    CHECK(t.pts.count == 2 && t.sourceFps() > 59.99 && t.sourceFps() < 60.01);
    CHECK(t.ptsSlow == 0 && t.ptsBurst == 0 && t.rxSlow == 1 && t.rxBurst == 1);
    CHECK(t.error.maximum == 13333 && t.early == 1 && t.late == 1);
    CHECK(t.key == 1 && t.feedSlow == 1 && t.parse.maximum == 400);
    CHECK(t.peak.rx == 30000 && t.peak.pts == 16667 && t.peak.bytes == 4096);
    CHECK(!t.peak.key);
    CHECK(t.peak.header == 1250 && t.peak.body == 8500 && t.peak.previousFeed == 20000);

    // A slow source interval split across windows should not look like jitter.
    t.reset(false);
    t.frame(43333, 75000, 76666, 1066666, 1000, true);
    CHECK(t.pts.count == 1 && t.ptsSlow == 1 && t.rxSlow == 1 && t.error.maximum == 0);
    CHECK(t.feed.count == 0 && t.peak.previousFeed == 0 && t.key == 1 && t.peak.key);
    t.reset(true);
    // Missing timestamps, duplicates, clock reversals and discontinuities.
    int64_t now = 1000;
    for (int stamp : {-1, -1, 1000, 1000, 999, 20000000}) {
        t.frame(now, now+100, now+500, stamp, 1024, false);
        now += 20000;
    }
    CHECK(t.rx.count == 5 && t.pts.count == 0 && t.error.format() == "-");
    CHECK(t.missing == 2 && t.jump == 1 && t.nonpositive == 2);
    CHECK(t.sourceFps() == 0 && t.peak.rx == 20000 && t.peak.pts < 0);
    std::puts("PASS screen timing, sender intervals, bursts and rolling percentiles");
}
