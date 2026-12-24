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
    FrontPatch patch = {.expected = {0x15, 0x400, 0x6456}, .product = 0x15, .rom = 0x400,
                        .soc = 0x420b0400, .lmp = 0x6287, .patch = 0x6457};
    assert(rootd_front_target(&g, ADAPTER_UNKNOWN) == ADAPTER_UNKNOWN);
    assert(rootd_front_target(&g, ADAPTER_REAR) == ADAPTER_REAR);
    assert(!rootd_front_probe_due(&g, &a, 0));
    a.role = ADAPTER_FRONT;
    a.native_bcm = true;
    assert(!rootd_front_probe_due(&g, &a, 0));
    a.native_bcm = false;
    // A UART mismatch is diagnostic even when a previous TCU used both retries.
    a.direct_qca = true;
    FrontGuard uart = {0};
    assert(rootd_front_sample(&uart, &a, 0, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(rootd_front_sample(&uart, &a, 5000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(uart.last == FRONT_FW_MISMATCH && !uart.attempts);
    assert(!rootd_front_begin(&uart, FRONT_REPAIR, 5000));
    uart.attempts = 2;
    assert(rootd_front_sample(&uart, &a, 10000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(!rootd_front_begin(&uart, FRONT_FALLBACK, 10000));
    assert(!uart.fallback);
    a.direct_qca = false;
    assert(rootd_front_probe_due(&g, &a, 0));
    assert(rootd_front_sample(&g, &a, 0, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(!rootd_front_probe_due(&g, &a, 4999));
    assert(rootd_front_sample(&g, &a, 5000, FRONT_FW_UNKNOWN, &patch) == FRONT_WAIT);
    assert(rootd_front_sample(&g, &a, 10000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    strcpy(a.owner, ":1.24");
    assert(rootd_front_sample(&g, &a, 15000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(rootd_front_sample(&g, &a, 20000, FRONT_FW_MISMATCH, &patch) == FRONT_REPAIR);

    // A decision deferred for parking/connection checks costs no attempts.
    assert(!g.attempts);
    assert(!rootd_front_begin(&g, FRONT_FALLBACK, 20000));
    assert(rootd_front_begin(&g, FRONT_REPAIR, 20000));
    rootd_front_forget(&g);
    assert(g.attempts == 1 && rootd_front_target(&g, ADAPTER_UNKNOWN) == ADAPTER_FRONT);
    assert(rootd_front_sample(&g, &a, 25000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(rootd_front_sample(&g, &a, 30000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(!rootd_front_begin(&g, FRONT_REPAIR, 139999));
    assert(!rootd_front_begin(&g, FRONT_FALLBACK, 140000));
    assert(rootd_front_sample(&g, &a, 140000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(rootd_front_sample(&g, &a, 145000, FRONT_FW_MISMATCH, &patch) == FRONT_REPAIR);
    assert(rootd_front_begin(&g, FRONT_REPAIR, 145000));
    assert(g.attempts == 2 && !g.fallback);
    assert(rootd_front_target(&g, ADAPTER_UNKNOWN) == ADAPTER_FRONT);

    // The second initialization may have succeeded. No fallback on a timeout.
    FrontGuard success = g;
    strcpy(a.owner, ":1.25");
    a.index = 4;
    strcpy(a.path, "/org/bluez/hci4");
    assert(rootd_front_sample(&g, &a, 150000, FRONT_FW_UNKNOWN, &patch) == FRONT_WAIT);
    assert(rootd_front_sample(&g, &a, 155000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(rootd_front_sample(&g, &a, 160000, FRONT_FW_MISMATCH, &patch) == FRONT_FALLBACK);
    assert(!rootd_front_begin(&g, FRONT_REPAIR, 300000));
    assert(rootd_front_begin(&g, FRONT_FALLBACK, 300000));
    rootd_front_forget(&g);
    assert(g.fallback && rootd_front_target(&g, ADAPTER_UNKNOWN) == ADAPTER_REAR);
    assert(!rootd_front_probe_due(&g, &a, 500000));
    assert(!rootd_front_begin(&g, FRONT_REPAIR, 500000));
    assert(!rootd_front_begin(&g, FRONT_FALLBACK, 500000));

    patch.patch = patch.expected.patch;
    for (int t = 150000; t <= 210000; t += 10000)
        assert(rootd_front_sample(&success, &a, t, FRONT_FW_WARM, &patch) == FRONT_WAIT);
    assert(success.last == FRONT_FW_WARM && !success.attempts && !success.fallback);
    assert(rootd_front_target(&success, ADAPTER_UNKNOWN) == ADAPTER_UNKNOWN);
    // A change in the target, live patch, or chip breaks the evidence sequence.
    patch.patch--;
    assert(rootd_front_sample(&success, &a, 220000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    patch.expected.patch++;
    assert(rootd_front_sample(&success, &a, 225000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    patch.soc++;
    assert(rootd_front_sample(&success, &a, 230000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    patch.patch--;
    assert(rootd_front_sample(&success, &a, 235000, FRONT_FW_MISMATCH, &patch) == FRONT_WAIT);
    assert(rootd_front_sample(&success, &a, 240000, FRONT_FW_MISMATCH, &patch) == FRONT_REPAIR);
    return 0;
}
