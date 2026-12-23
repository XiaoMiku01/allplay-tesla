#define _POSIX_C_SOURCE 200809L
#include "view_stats.h"

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "view stats line %d: %s\n", __LINE__, #cond); return 1; \
} } while (0)

int main(void) {
    ViewStats s = {0};
    HudSeries series;
    int64_t now = view_time_us();
    view_stats_read(&s, now, &series);
    CHECK(series.fps == -1 && series.tenths == -1);
    s.known = true;
    for (int i = 0; i < 900; ++i) {
        now += 16667;
        const int delay = i < 600 ? 9000 : 18000;
        view_stats_record(&s, true, true, now - delay, now, "video", "xpresent");
    }
    // More than one lap of the bounded history. Exactly ten seconds remain.
    view_stats_read(&s, now, &series);
    CHECK(s.used == 600 && series.fps == 60 && series.tenths == 180);
    for (int i = 0; i < HUD_BINS; ++i) {
        CHECK(series.rates[i] == 60);
        CHECK(series.delays[i] == (i < 10 ? 90 : 180));
    }
    view_stats_record(&s, true, false, 0, now + 500000, "video", "xpresent");
    view_stats_read(&s, now + 1000000, &series);
    CHECK(series.fps == 0 && series.tenths == -1);
    CHECK(series.rates[17] == 60 && series.rates[18] == 0 && series.delays[18] == -1);
    view_stats_read(&s, now + 10000000, &series);
    CHECK(!s.used);
    for (int i = 0; i < HUD_BINS; ++i)
        CHECK(series.rates[i] == 0 && series.delays[i] == -1);
    now += 12000000;
    view_stats_record(&s, false, true, now - 5000, now, "settings", "software");
    view_stats_record(&s, true, true, 0, now + 100000, "video", "software");
    view_stats_read(&s, now + 100000, &series);
    CHECK(series.fps == 1 && series.tenths == -1 && series.rates[18] == -1);
    CHECK(series.rates[19] == 2 && series.delays[19] == -1);
    puts("PASS two 10-second histories, 1-second readouts, wrap, idle and visibility");
}
