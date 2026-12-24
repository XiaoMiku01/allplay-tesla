#include "rootd_front_guard.h"
#include <assert.h>
#include <string.h>

int main(void) {
    assert(rootd_front_stationary("\"P\"", "\"0.000\""));
    assert(rootd_front_stationary("\"P\"", "\"0\""));
    assert(!rootd_front_stationary("\"D\"", "\"0.000\""));
    assert(!rootd_front_stationary(NULL, "\"0\""));
    const char *invalid[] = {"", "0", "\"0.", "\"0.\"", "\"0.01\"", "\"0\"x", "\"nan\"", NULL};
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; ++i)
        assert(!rootd_front_stationary("\"P\"", invalid[i]));

    AllplayAdapter a = {.role = ADAPTER_REAR, .index = 3, .path = "/org/bluez/hci3",
                        .owner = ":1.23", .address = "01:02:03:04:05:06"};
    FrontGuard g = {0};
    assert(!rootd_front_probe_due(&g, &a, 0));
    a.role = ADAPTER_FRONT;
    assert(rootd_front_probe_due(&g, &a, 0));
    assert(!rootd_front_sample(&g, &a, 0, FRONT_FW_COLD));
    assert(g.cold && !rootd_front_sample(&g, &a, 4999, FRONT_FW_COLD));
    assert(!rootd_front_sample(&g, &a, 5000, FRONT_FW_UNKNOWN));
    assert(g.cold && !rootd_front_sample(&g, &a, 10000, FRONT_FW_COLD));
    strcpy(a.owner, ":1.24");
    assert(!rootd_front_sample(&g, &a, 15000, FRONT_FW_COLD));
    assert(rootd_front_sample(&g, &a, 20000, FRONT_FW_COLD));
    rootd_front_attempt(&g, 20000);
    rootd_front_forget(&g);
    assert(!rootd_front_sample(&g, &a, 25000, FRONT_FW_COLD));
    assert(!rootd_front_sample(&g, &a, 30000, FRONT_FW_COLD));
    assert(!rootd_front_sample(&g, &a, 140000, FRONT_FW_COLD)); // long gap
    assert(rootd_front_sample(&g, &a, 145000, FRONT_FW_COLD));
    rootd_front_attempt(&g, 145000);
    assert(!rootd_front_sample(&g, &a, 270000, FRONT_FW_COLD));
    assert(!rootd_front_sample(&g, &a, 275000, FRONT_FW_COLD)); // budget exhausted
    for (int t = 280000; t <= 340000; t += 10000)
        assert(!rootd_front_sample(&g, &a, t, FRONT_FW_WARM));
    assert(!g.cold && !g.attempts);
    assert(!rootd_front_sample(&g, &a, 350000, FRONT_FW_COLD));
    assert(rootd_front_sample(&g, &a, 355000, FRONT_FW_COLD));
    return 0;
}
