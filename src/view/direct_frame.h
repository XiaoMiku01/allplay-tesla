#pragma once

#include <X11/Xlib.h>
#include <stdbool.h>

// The V1 message names a shared pixmap, not an immutable copy of its pixels.
// Only the viewer thread reads this queue. Peek at its cached head without
// flushing or waiting; the ordinary event loop still consumes it in order.
static inline bool direct_frame_superseded(Display *d, const XClientMessageEvent *frame) {
    const long *m = frame->data.l;
    if (m[1] != 1 || !XEventsQueued(d, QueuedAlready)) return false;
    XEvent next;
    XPeekEvent(d, &next);
    const XClientMessageEvent *n = &next.xclient;
    // Field 4 is a wrapping arrival timestamp. Keep the last notification's
    // timestamp by queue order, never by comparing two clock readings.
    return next.type == ClientMessage && n->format == 32 && n->window == frame->window &&
           n->message_type == frame->message_type && n->data.l[0] == m[0] &&
           n->data.l[1] == 1 && n->data.l[2] == m[2] && n->data.l[3] == m[3];
}

// Xlib can buffer events during drawing after XPending last returned zero.
// Poll the other descriptors as well, but never sleep through a cached event.
static inline int view_poll_timeout(Display *d, int timeout) {
    return XEventsQueued(d, QueuedAlready) ? 0 : timeout;
}
