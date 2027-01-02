#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace allplay {

// All local times are monotonic microseconds. The pump already has a one-slot
// buffer (Video::latest). Scheduling it here keeps both the decoder and the
// event pipe live, without retaining extra VA surfaces.
class VideoPacing {
    static constexpr int64_t second = 1000000;
    static constexpr int64_t lead = 7500; // VA sync + pixmap and compositor headroom
    static constexpr int64_t jitter = 2000;
    int64_t blank = -1, epoch = 0, lastDecoded = -1, lastPts = -1, predicted = 0;
    int64_t touchUntil = 0;
    int64_t outputCost = 0;
    uint64_t pending = 0;
    int64_t due = 0, started = 0;

    // Round from an absolute phase, not from the time the last poll woke up.
    static int64_t nearestTick(int64_t phase, int64_t time) {
        const int64_t delta = time - phase;
        const auto slot = (delta * hz + (delta < 0 ? -second/2 : second/2)) / second;
        return phase + (slot * second + (slot < 0 ? -hz/2 : hz/2)) / hz;
    }

    int64_t deadline(int64_t decoded, int64_t pts, int64_t now) {
        const int64_t elapsed = decoded - lastDecoded;
        const int64_t step = pts >= 0 && lastPts >= 0 ? pts - lastPts : 0;
        const bool restart = lastDecoded < 0 || elapsed < 0 || elapsed > 100000;
        lastDecoded = decoded;
        lastPts = pts;
        if (restart) {
            epoch = decoded + jitter;
            predicted = decoded;
            return decoded; // First frame after startup or an idle period.
        }

        // A sender timestamp is only an interval. Rebase on clock jumps, missing
        // timestamps and stalls instead of trying to catch up with a long queue.
        const bool timed = step >= 8000 && step <= 100000 &&
                           std::abs(predicted + step - decoded) <= 20000;
        if (timed) {
            predicted += step;
            predicted += (decoded - predicted) / 8;
        } else {
            predicted = decoded;
        }
        const int64_t target = predicted + jitter;
        // Leave headroom for a slow GPU or pipe. Never build a standing queue
        // just to smooth input when the last output already took a full tick.
        const int64_t reserve = outputCost + 2000;
        const int64_t budget = second / hz - reserve;
        if (budget <= 0) return decoded;
        if (synced(now)) {
            // Merge jitter correction and scanout alignment into ONE deadline.
            // Never defer a late picture past an imminent refresh for smoothing.
            const int64_t next = blank + (((now - blank) * hz / second + 1) * second + hz/2) / hz;
            const auto slot = nearestTick(blank - lead, target);
            // Keep a stable phase, but leave enough of this particular tick
            // for the measured output cost and compositor headroom.
            const auto latest = next - std::max(lead, reserve);
            return std::min({slot, latest, decoded + std::min(budget, maxSyncWait)});
        }
        // No display clock (including the software/pipe path). Preserve slower,
        // non-divisor PTS cadences instead of rounding 25 ms to 16 or 33 ms.
        const auto slot = timed && step > 20000 ? target : nearestTick(epoch, target);
        return std::min(slot, decoded + std::min(budget, maxSoftWait));
    }

public:
    static constexpr int64_t hz = 60;
    static constexpr int64_t maxSyncWait = 8000, maxSoftWait = 4000;
    struct Sample {
        unsigned pacedFrames = 0, touchFast = 0, replaced = 0, syncFrames = 0;
        int64_t totalWait = 0, maxWait = 0;
    } sample;

    void reset() {
        lastDecoded = lastPts = -1;
        outputCost = 0;
        pending = 0;
    }
    void submitted(int64_t duration) {
        // Respond to a spike immediately, then decay its influence over a few frames.
        outputCost = std::max(std::clamp<int64_t>(duration, 0, 33333), outputCost * 7 / 8);
    }
    void detach() {
        reset();
        blank = -1;
    }
    void touch(int64_t now) { touchUntil = now + 120000; }
    bool synced(int64_t now) const {
        return blank >= 0 && now >= blank && now - blank < second;
    }
    void vblank(int64_t stamp, int64_t now) {
        if (stamp > blank && stamp <= now && now - stamp < 100000) blank = stamp;
    }

    // Return an absolute wakeup time or zero to submit now. Recheck after
    // EVERY wakeup, including HID, viewer replacement and newer pictures.
    int64_t schedule(uint64_t number, int64_t decoded, int64_t pts, int64_t now,
                     bool pressed, bool immediate) {
        const bool interacting = pressed || now < touchUntil;
        if (pending != number) {
            auto next = deadline(decoded, pts, now);
            // A burst may replace the pending picture but cannot extend its wait.
            if (pending) ++sample.replaced;
            due = pending ? std::min(due, next) : next;
            pending = number;
            started = now;
        }
        if (!interacting && !immediate && now < due) return due;
        if (synced(now)) ++sample.syncFrames;
        if (interacting) ++sample.touchFast;
        if (now > started) {
            ++sample.pacedFrames;
            sample.totalWait += now - started;
            sample.maxWait = std::max(sample.maxWait, now - started);
        }
        pending = 0;
        return 0;
    }
};
} // namespace allplay
