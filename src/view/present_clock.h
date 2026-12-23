// Read the display clock, not the off-screen AllPlay window's virtual CRTC.
// Only the receiver paces frames. Once the shared VA pixmap is ready, the
// viewer must composite it immediately, before the producer can reuse it.
#ifndef ALLPLAY_PRESENT_CLOCK_H
#define ALLPLAY_PRESENT_CLOCK_H

#include <X11/Xmd.h>
#include <X11/extensions/presentproto.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    xcb_connection_t *connection;
    uint32_t root, eid, serial;
    uint8_t opcode;
    uint64_t started, ust, msc, last_valid;
    bool pending, reported;
} PresentClock;

static xcb_extension_t present_extension = {PRESENT_NAME, 0};

static uint64_t present_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void present_clock_close(PresentClock *p) {
    if (p->connection) xcb_disconnect(p->connection);
    *p = (PresentClock){0};
}

// Open at startup. Keep probe replies and any errors separate from Xlib's
// input queue, so neither touch dispatch nor drawing waits for a vblank.
static void present_clock_open(PresentClock *p, const char *display, uint32_t root) {
    const char *mode = getenv("ALLPLAY_PACING");
    if (mode && !strcmp(mode, "off")) return;
    p->connection = xcb_connect(display, NULL);
    if (!p->connection || xcb_connection_has_error(p->connection)) {
        present_clock_close(p);
        return;
    }
    const xcb_query_extension_reply_t *ext =
        xcb_get_extension_data(p->connection, &present_extension);
    if (!ext || !ext->present) {
        present_clock_close(p);
        return;
    }
    p->root = root;
    p->opcode = ext->major_opcode;
}

// The build image has the X11 protocol headers but no xcb/present.h.
// Both requests have fixed, four-byte-aligned wire layouts. XCB requires
// two scratch iovecs before the first part of each request.
static bool present_request(PresentClock *p, uint8_t minor, void *data, size_t size) {
    struct iovec parts[3] = {{0}, {0}, {data, size}};
    const xcb_protocol_request_t request = {1, &present_extension, minor, 1};
    return xcb_send_request(p->connection, 0, &parts[2], &request) != 0;
}

static void present_next_msc(PresentClock *p) {
    // Divisor 1 with remainder 0 requests the next vblank, not an immediate
    // timestamp partway through the current refresh interval.
    xPresentNotifyMSCReq req = {.window = p->root, .serial = ++p->serial, .divisor = 1};
    p->pending = present_request(p, X_PresentNotifyMSC, &req, sizeof req);
    if (!p->pending || xcb_flush(p->connection) <= 0) present_clock_close(p);
}

static void present_clock_sample(PresentClock *p) {
    if (!p->connection) return;
    uint64_t now = present_now_us();
    if (now - p->started < 500000) return;
    if (p->pending) {
        // A stalled server must never accumulate requests for the same root.
        present_clock_close(p);
        return;
    }
    if (!p->eid) {
        p->serial = p->eid = xcb_generate_id(p->connection);
        xPresentSelectInputReq select = {.eid = p->eid, .window = p->root,
                                         .eventMask = PresentCompleteNotifyMask};
        if (!present_request(p, X_PresentSelectInput, &select, sizeof select)) {
            present_clock_close(p);
            return;
        }
    }
    p->started = now;
    p->ust = 0;
    present_next_msc(p);
}

static void present_clock_event(PresentClock *p, const xcb_generic_event_t *event) {
    if (!p->pending || event->response_type != XCB_GE_GENERIC) return;
    // XCB inserts full_sequence after byte 32 of every GenericEvent.
    xPresentCompleteNotify n;
    memcpy(&n, event, 32);
    if (n.extension != p->opcode || n.length != 2 || n.evtype != PresentCompleteNotify ||
        n.kind != PresentCompleteKindNotifyMSC || n.window != p->root ||
        n.eid != p->eid || n.serial != p->serial) return;
    memcpy(&n.msc, event + 1, sizeof n.msc);
    p->pending = false;
    uint64_t now = present_now_us();
    // The receiver only accepts local CLOCK_MONOTONIC timestamps. Some X
    // servers use another clock or generate synthetic, irregular ticks.
    if (!n.ust || n.ust > now || now - n.ust > 12000 || now - p->started > 100000) return;
    if (!p->ust) {
        p->ust = n.ust;
        p->msc = n.msc;
        present_next_msc(p);
        return;
    }
    uint64_t period = n.ust - p->ust;
    if (n.msc != p->msc + 1 || period < 15700 || period > 17600) return;
    // The event pipe also carries touches. Drop optional timing feedback
    // rather than waiting for pipe space when the receiver is busy.
    struct pollfd out = {STDOUT_FILENO, POLLOUT, 0};
    if (poll(&out, 1, 0) != 1 || !(out.revents & POLLOUT)) return;
    printf("vblank %llu %u\n", (unsigned long long)(n.ust / 1000000),
           (unsigned)(n.ust % 1000000));
    p->last_valid = n.ust;
    if (!p->reported) {
        fprintf(stderr, "AllPlay view clock=XPresent period_us=%llu mono_ms=%llu\n",
                (unsigned long long)period, (unsigned long long)(now / 1000));
        p->reported = true;
    }
}

static void present_clock_drain(PresentClock *p, short revents) {
    if (!p->connection || !revents) return;
    xcb_generic_event_t *event;
    while (p->connection && (event = xcb_poll_for_event(p->connection))) {
        if (!event->response_type) present_clock_close(p);
        else present_clock_event(p, event);
        free(event);
    }
    if (p->connection && ((revents & (POLLERR | POLLHUP | POLLNVAL)) ||
                          xcb_connection_has_error(p->connection)))
        present_clock_close(p);
}

#endif
