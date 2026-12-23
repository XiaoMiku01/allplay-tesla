#pragma once

#include "timing_samples.h"

namespace allplay {

// One reader thread per screen stream. Arrival is measured after the entire
// body has been read in user space. Its spacing also reflects local work on
// the previous packet, so the residual is not a network latency measurement.
struct ScreenTiming {
    TimingSamples<> pts, rx, error, header, body, parse, feed;
    int64_t prevPts = -1, prevRx = 0, prevFeed = 0, ptsSpan = 0;
    unsigned missing = 0, nonpositive = 0, jump = 0;
    unsigned ptsSlow = 0, rxSlow = 0, ptsBurst = 0, rxBurst = 0, late = 0, early = 0;
    unsigned key = 0, feedSlow = 0, configs = 0, changed = 0, invalidConfig = 0;
    unsigned unready = 0, unknown = 0, shortBody = 0, oversize = 0, authFail = 0;
    unsigned readEnd = 0, timeouts = 0, emptyPolls = 0;

    // Keep context for the most delayed arrival relative to the source.
    // With no timing information, fall back to the longest observed gap.
    struct Gap {
        int64_t rx = 0, pts = -1, header = 0, body = 0, previousFeed = 0;
        unsigned bytes = 0;
        bool key = false;
    } peak;

    void frame(int64_t beforeHeader, int64_t afterHeader, int64_t arrival,
               int64_t stamp, unsigned bytes, bool randomAccess) {
        const int64_t waitUs = afterHeader - beforeHeader;
        const int64_t bodyUs = arrival - afterHeader;
        header.add(waitUs);
        body.add(bodyUs);
        key += randomAccess;
        missing += stamp < 0;
        if (prevRx && arrival >= prevRx) {
            const int64_t gap = arrival - prevRx;
            rx.add(gap);
            rxSlow += gap > 25000;
            rxBurst += gap < 8000;
            int64_t delta = -1;
            if (stamp >= 0 && prevPts >= 0) {
                const int64_t step = stamp - prevPts;
                if (step <= 0) ++nonpositive;
                else if (step > 10000000) ++jump; // Beyond the reader's idle timeout.
                else {
                    delta = step;
                    pts.add(step);
                    ptsSpan += step;
                    ptsSlow += step > 25000;
                    ptsBurst += step < 8000;
                    error.add(gap > step ? gap - step : step - gap);
                    late += gap - step > 8000;
                    early += step - gap > 8000;
                }
            }
            if ((delta >= 0 && (peak.pts < 0 || gap - delta > peak.rx - peak.pts)) ||
                (delta < 0 && peak.pts < 0 && gap > peak.rx))
                peak = {gap, delta, waitUs, bodyUs, prevFeed, bytes, randomAccess};
        }
        prevPts = stamp;
        prevRx = arrival;
        prevFeed = 0; // A gated frame never enters the decoder.
    }

    void delivered(int64_t begin, int64_t end) {
        parse.add(begin - prevRx);
        prevFeed = end - begin;
        feed.add(prevFeed);
        feedSlow += prevFeed > 16667;
    }

    double sourceFps() const { return ptsSpan ? 1e6 * pts.count / ptsSpan : 0; }

    void reset(bool disconnected) {
        // Keep the interval across successive five-second windows.
        const auto lastRx = prevRx, lastPts = prevPts, lastFeed = prevFeed;
        *this = {};
        if (!disconnected) {
            prevRx = lastRx;
            prevPts = lastPts;
            prevFeed = lastFeed;
        }
    }
};

} // namespace allplay
