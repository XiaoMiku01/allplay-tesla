#pragma once

// X11 root properties on the same display as AllPlayView. Both are CARDINAL,
// format 32. The viewer requests an action, QtCar publishes the actual result.
#define ALLPLAY_REQUEST_ATOM "_ALLPLAY_REQUEST_V1"  // pending actions, in order
#define ALLPLAY_LAYOUT_ATOM  "_ALLPLAY_LAYOUT_V1"   // [width, height, flags]
// The offscreen viewer owns this selection. Only that window receives the
// format-32 ClientMessages [phase | slot bit, local x, local y, width, height].
#define ALLPLAY_TOUCH_ATOM "_ALLPLAY_TOUCH_V1"
enum {
    ALLPLAY_DOWN = 1, ALLPLAY_MOVE, ALLPLAY_UP, ALLPLAY_CANCEL,
    ALLPLAY_SECOND = 0x100
};

enum { ALLPLAY_EXPAND = 1, ALLPLAY_SHRINK };
enum {
    ALLPLAY_CONTROLS = 1, ALLPLAY_CAN_EXPAND = 2, ALLPLAY_WIDE = 4,
    ALLPLAY_MULTITOUCH = 8,
    // The minimized AppWindow is narrow, but the next presentation is wide.
    ALLPLAY_KEEP_WIDE_VIDEO = 16,
    // Toggle on each actual return for a parking or driver warning.
    // The viewer can detect a round trip even if X coalesces
    // both layout updates into one property read. Not a permission flag.
    ALLPLAY_ASSIST_RETURN = 32
};
