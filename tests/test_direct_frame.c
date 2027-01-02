#include "direct_frame.h"
#include "carplay_controls.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "direct frame line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

// In-memory Xlib queue. No display server is needed. Peeking at an empty
// queue would block on a real connection and is a test failure here.
static const XEvent *head;
static int queued;

int XEventsQueued(Display *d, int mode) {
    CHECK(!d && mode == QueuedAlready);
    return queued;
}

int XPeekEvent(Display *d, XEvent *event) {
    CHECK(!d && queued > 0);
    *event = *head;
    return 1;
}

static XEvent frame(unsigned long serial, uint32_t timestamp) {
    XEvent event = {.xclient = {.type = ClientMessage, .window = 7, .format = 32,
                                .serial = serial, .message_type = 42,
                                .data.l = {8, 1, 0, CARPLAY_DIRECT_CLOCK | CARPLAY_CODEC_H264,
                                           (long)timestamp}}};
    return event;
}

int main(void) {
    const XEvent first = frame(1, UINT32_MAX);
    CHECK(!direct_frame_superseded(NULL, &first.xclient));
    CHECK(view_poll_timeout(NULL, -1) == -1 && view_poll_timeout(NULL, 37) == 37);

    // The last timestamp wraps. Keep it and submit the shared pixels once.
    XEvent burst[8];
    for (unsigned i = 0; i < 8; ++i) burst[i] = frame(i + 1, UINT32_MAX - 4 + i);
    head = burst;
    queued = 8;
    CHECK(view_poll_timeout(NULL, -1) == 0 && view_poll_timeout(NULL, 37) == 0);
    int submitted = 0;
    while (queued) {
        const XEvent *current = head++;
        --queued;
        if (direct_frame_superseded(NULL, &current->xclient)) continue;
        CHECK(current->xclient.serial == 8 && current->xclient.data.l[4] == 2);
        ++submitted;
    }
    CHECK(submitted == 1);

    // The second queued event matches. Never skip over the first to find it.
    XEvent pair[] = {frame(2, 10), frame(3, 20)};
    head = pair;
    queued = 2;
    const int barriers[] = {ButtonPress, ButtonRelease, MotionNotify, Expose, ConfigureNotify,
                            PropertyNotify, MapNotify, UnmapNotify, DestroyNotify};
    for (size_t i = 0; i < sizeof barriers / sizeof *barriers; ++i) {
        pair[0].type = barriers[i];
        CHECK(!direct_frame_superseded(NULL, &first.xclient));
    }
    pair[0] = frame(2, 10);
    XClientMessageEvent *next = &pair[0].xclient;
    next->message_type++; // A touch ClientMessage.
    CHECK(!direct_frame_superseded(NULL, &first.xclient));
    next->message_type--;
    next->window++;
    CHECK(!direct_frame_superseded(NULL, &first.xclient));
    next->window--;
    next->format = 8;
    CHECK(!direct_frame_superseded(NULL, &first.xclient));
    next->format = 32;
    // Different pixmap, heartbeat, split state, clock or codec.
    for (int field = 0; field < 4; ++field) {
        next->data.l[field] ^= 1;
        CHECK(!direct_frame_superseded(NULL, &first.xclient));
        next->data.l[field] ^= 1;
    }
    next->data.l[3] = CARPLAY_DIRECT_CLOCK | CARPLAY_CODEC_HEVC;
    CHECK(!direct_frame_superseded(NULL, &first.xclient));
    pair[0] = frame(2, 10);
    XEvent heartbeat = first;
    heartbeat.xclient.data.l[1] = 0;
    CHECK(!direct_frame_superseded(NULL, &heartbeat.xclient));
    CHECK(direct_frame_superseded(NULL, &first.xclient));
    puts("PASS direct frame burst 8 -> 1, queue boundaries, timestamp wrap and poll wakeup");
}
