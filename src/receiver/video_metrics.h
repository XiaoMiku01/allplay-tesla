#pragma once

#include "native_video.h"
#include "timing_samples.h"
#include "video_pacing.h"
#include <sys/resource.h>

namespace allplay {

// One bounded sample window per receiver. Only print elapsed times and counts,
// never touch coordinates, video data or device identifiers.
struct VideoMetrics {
    using Times = TimingSamples<192>;
    Times receiveDecode, queue, output, total, interval;
    Times vaSync, vaPut, xSync, notify, rawRender, rawPipe, hidSend;
    int64_t lastSubmit = 0;
    unsigned ptsFrames = 0, slowIntervals = 0, slowOutput = 0;
    rusage cpu{};

    void submit(int64_t received, int64_t decoded, int64_t start, int64_t done,
                const NativeVideo::Timings* gpu, int64_t pipeStart) {
        if (lastSubmit) {
            interval.add(done - lastSubmit);
            if (done - lastSubmit > 25000) ++slowIntervals;
        }
        lastSubmit = done;
        if (received > 0 && received <= decoded) {
            receiveDecode.add(decoded - received);
            total.add(done - received);
        }
        queue.add(start - decoded);
        output.add(done - start);
        if (done - start > 16667) ++slowOutput;
        if (gpu) {
            vaSync.add(gpu->vaSyncUs);
            vaPut.add(gpu->vaPutUs);
            xSync.add(gpu->xSyncUs);
            notify.add(gpu->notifyUs);
        } else {
            rawRender.add(pipeStart - start);
            rawPipe.add(done - pipeStart);
        }
    }

    void finish(double seconds, int64_t now, const VideoPacing::Sample& pacing) {
        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        const auto cpuUs = [](const rusage& r) {
            return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000LL +
                   r.ru_utime.tv_usec + r.ru_stime.tv_usec;
        };
        if (seconds > 0) {
            std::fprintf(stderr,
                "AllPlay video timing mono_ms=%lld n=%zu p50/p95/max "
                "rx_decode_ms=%s queue_ms=%s output_ms=%s rx_submit_ms=%s submit_gap_ms=%s "
                "va_sync_ms=%s va_put_ms=%s x_sync_ms=%s notify_ms=%s render_ms=%s pipe_ms=%s "
                "hid_send_ms=%s hid_events=%zu gap_gt25=%u output_gt16=%u "
                "replaced_pending=%u sync_frames=%u cpu_pct=%.1f involuntary_cs=%ld\n",
                (long long)(now / 1000), output.count,
                receiveDecode.format().c_str(), queue.format().c_str(), output.format().c_str(),
                total.format().c_str(), interval.format().c_str(), vaSync.format().c_str(),
                vaPut.format().c_str(), xSync.format().c_str(), notify.format().c_str(),
                rawRender.format().c_str(), rawPipe.format().c_str(), hidSend.format().c_str(),
                hidSend.count, slowIntervals, slowOutput, pacing.replaced, pacing.syncFrames,
                (cpuUs(usage) - cpuUs(cpu)) / (seconds * 10000.), usage.ru_nivcsw - cpu.ru_nivcsw);
        }
        *this = {};
        lastSubmit = now;
        cpu = usage;
    }
};
} // namespace allplay
