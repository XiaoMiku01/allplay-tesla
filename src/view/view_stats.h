// Viewer-side timing uses only completed, newly submitted video pictures.
#ifndef ALLPLAY_VIEW_STATS_H
#define ALLPLAY_VIEW_STATS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

// Ten seconds at 60 Hz, with margin for bursts around a clock boundary.
enum { RECENT_FRAMES = 768, LOG_FRAMES = 256, HUD_BINS = 20, HUD_BUCKET_US = 500000 };
typedef struct {
    unsigned count, maximum, values[LOG_FRAMES];
} ViewTimes;

typedef struct {
    int64_t submitted;
    int delay;
} ViewSample;

typedef struct {
    int fps, tenths;
    int rates[HUD_BINS], delays[HUD_BINS];
} HudSeries;

typedef struct {
    int64_t start, last, visible_since;
    bool direct, known;
    unsigned frames, hidden, over50, over100;
    ViewTimes gaps, delays;
    ViewSample recent[RECENT_FRAMES];
    unsigned next, used;
} ViewStats;

static int64_t view_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void view_time_add(ViewTimes *series, unsigned us) {
    series->values[series->count++ % LOG_FRAMES] = us;
    if (us > series->maximum) series->maximum = us;
}

static int compare_view_times(const void *a, const void *b) {
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return (x > y) - (x < y);
}

// Three seconds at 60 Hz fit in the fixed sample storage. Sort only on log
// boundaries. Retain the full count and maximum even in longer bursts.
static void view_time_format(char *out, size_t size, ViewTimes *series) {
    unsigned n = series->count < LOG_FRAMES ? series->count : LOG_FRAMES;
    if (!n) {
        snprintf(out, size, "-");
        return;
    }
    qsort(series->values, n, sizeof(unsigned), compare_view_times);
    snprintf(out, size, "%.1f/%.1f/%.1f", series->values[(n - 1) / 2] / 1000.,
             series->values[(95 * n - 1) / 100] / 1000., series->maximum / 1000.);
}

static void view_stats_pause(ViewStats *s) {
    // Hidden / settings time must not count as an inter-frame stall.
    s->used = 0;
    s->last = 0;
    s->visible_since = 0;
}

static void view_stats_record(ViewStats *s, bool visible, bool fresh, int64_t received,
                              int64_t now, const char *state, const char *clock) {
    if (!s->start) s->start = now;
    if (visible && !s->visible_since) s->visible_since = now;
    if (!visible) {
        view_stats_pause(s);
        if (fresh) ++s->hidden;
    } else if (fresh) {
        if (s->last) {
            int64_t gap = now - s->last;
            if (gap > 50000) ++s->over50;
            if (gap > 100000) ++s->over100;
            view_time_add(&s->gaps, gap > UINT32_MAX ? UINT32_MAX : (unsigned)gap);
        }
        ++s->frames;
        s->last = now;
        int delay = -1;
        if (received > 0 && now >= received && now - received <= 2000000) {
            delay = (int)(now - received);
            view_time_add(&s->delays, delay);
        }
        s->recent[s->next] = (ViewSample){now, delay};
        s->next = (s->next + 1) % RECENT_FRAMES;
        if (s->used < RECENT_FRAMES) ++s->used;
    }
    int64_t elapsed = now - s->start;
    if (elapsed < 3000000) return;
    char gaps[48], delays[48];
    view_time_format(gaps, sizeof gaps, &s->gaps);
    view_time_format(delays, sizeof delays, &s->delays);
    fprintf(stderr, "AllPlay view %s %.2fs frames=%u present_fps=%.1f mono_ms=%lld "
            "visible=%d state=%s hidden_frames=%u clock=%s "
            "gap_ms_p50/p95/max=%s gap_gt50=%u gap_gt100=%u "
            "local_ms_p50/p95/max=%s local_samples=%u\n",
            s->direct ? "direct" : "pipe", elapsed / 1e6, s->frames,
            s->frames * 1e6 / elapsed, (long long)(now / 1000), visible, state,
            s->hidden, clock, gaps, s->over50, s->over100, delays, s->delays.count);
    s->start = now;
    s->frames = s->hidden = s->over50 = s->over100 = 0;
    s->gaps.count = s->gaps.maximum = s->delays.count = s->delays.maximum = 0;
}

// Rebuild from submission times, not timer wakeups. Empty measured intervals
// have a rate of zero but no latency. No history precedes a visible session.
static void view_stats_read(ViewStats *s, int64_t now, HudSeries *out) {
    int frames[HUD_BINS] = {0}, samples[HUD_BINS] = {0};
    int64_t totals[HUD_BINS] = {0};
    unsigned count = 0;
    while (count < s->used) {
        const ViewSample *sample = &s->recent[(s->next + RECENT_FRAMES - count - 1) % RECENT_FRAMES];
        const int64_t age = now - sample->submitted;
        if (age >= HUD_BINS * HUD_BUCKET_US) break;
        const int i = HUD_BINS - 1 - (int)(age / HUD_BUCKET_US);
        ++frames[i];
        if (sample->delay >= 0) {
            totals[i] += sample->delay;
            ++samples[i];
        }
        ++count;
    }
    s->used = count;
    for (int i = 0; i < HUD_BINS; ++i) {
        const int64_t end = now - (HUD_BINS - 1 - i) * HUD_BUCKET_US;
        const bool valid = s->known && s->visible_since && end >= s->visible_since;
        out->rates[i] = valid ? frames[i] * 2 : -1;
        out->delays[i] = samples[i] ? (int)((totals[i] + samples[i]*50) / (samples[i]*100)) : -1;
    }
    const int n = HUD_BINS - 1;
    const int measured = samples[n-1] + samples[n];
    out->fps = s->known ? frames[n-1] + frames[n] : -1;
    out->tenths = measured ?
        (int)((totals[n-1] + totals[n] + measured * 50) / (measured * 100)) : -1;
}

#endif
