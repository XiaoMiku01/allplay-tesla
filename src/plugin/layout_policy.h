#pragma once
#include "layout_protocol.h"

// Native QtCar window policy. Time is monotonic milliseconds. QtCar owns
// the actual size and foreground, even when it declines a request.
namespace allplay {
enum class Gear { Unknown, Park, Reverse, Neutral, Drive };
// Present moves just the content view between the native top and bottom bars.
enum class Action { Idle, Shrink, Select, Dismiss, Present };

struct WindowState {
    Gear gear = Gear::Unknown;
    bool active = false, otherApp = false, covered = false;
    bool allowed = false, wide = false;
    bool presented = false; // content view is reparented to the center display
    bool settled = true;    // QtCar has finished opening/resizing the active app
    bool parkAssist = false; // the cluster is showing the proximity visualization
    bool driverAlert = false;

    bool needsCluster() const { return parkAssist || driverAlert; }
};

// QtCar normally releases a user-opened gear strip after five seconds.
// A cancelled gesture can leave that timer paused. Only time a fresh
// opening seen here, never a panel inherited from another app or gear.
class GearStripTimeout {
    Gear observed = Gear::Unknown;
    bool armed = false;
    long long idleSince = -1;
public:
    bool expired(Gear gear, bool showing, bool temporary, bool touched, long long now) {
        if (gear != observed || !showing || !temporary) {
            observed = gear;
            armed = !showing && (gear == Gear::Park || gear == Gear::Drive);
            idleSince = -1;
            return false;
        }
        if (!armed) return false;
        if (touched) idleSince = -1;
        else if (idleSince < 0) idleSince = now;
        // Give the stock timeout and its closing animation priority.
        if (idleSince < 0 || now - idleSince < 5500) return false;
        armed = false;
        return true;
    }
};

class LayoutPolicy {
    static constexpr long long foregroundGraceMs = 700;
    static constexpr long long rightWindowMs = 5000;
    static constexpr long long restoreTimeoutMs = 10000;
    enum class Restore { Off, Right, Full };
    Restore restore = Restore::Off;
    bool camera = false, reversing = false, wantWide = false;
    bool lastWide = false, lastPark = false;
    long long lastForeground = -1000;
    long long deadline = 0, retry = 0, nextShrink = 0;
    bool rightOpened = false;
    long long rightSince = -1;

    static bool fullWidthGear(Gear gear) {
        return gear == Gear::Park || gear == Gear::Drive;
    }

    bool canShowRight(const WindowState &s) const {
        return !camera && !reversing && !s.covered && s.allowed &&
               s.gear != Gear::Unknown && s.gear != Gear::Reverse;
    }

    bool canExpand(const WindowState &s) const {
        return s.active && canShowRight(s) && !s.needsCluster() && fullWidthGear(s.gear);
    }

    void rememberForeground(const WindowState &s, long long now) {
        lastForeground = now;
        lastWide = s.wide || s.presented;
        lastPark = s.gear == Gear::Park;
    }

    void cancelRestore() {
        restore = Restore::Off;
        lastForeground = -1000;
        rightOpened = false;
        rightSince = -1;
    }

    void resetTimers(long long now) {
        deadline = now + restoreTimeoutMs;
        retry = now;
        rightOpened = false;
        rightSince = -1;
    }

    void interrupted(const WindowState &s, long long now) {
        if (s.otherApp) {
            cancelRestore();
        } else if (restore == Restore::Off) {
            // The host may drop foreground or shrink before a popup or gear
            // notification. A second interruption keeps the original width.
            const bool recent = now - lastForeground <= foregroundGraceMs;
            if (s.active || recent)
                restore = s.wide || s.presented || wantWide || (recent && lastWide)
                        ? Restore::Full : Restore::Right;
        }
        wantWide = false;
        resetTimers(now);
    }

    Action shrink(long long now) {
        if (now < nextShrink) return Action::Idle;
        nextShrink = now + 1000;
        return Action::Shrink;
    }

    Action expand() {
        cancelRestore();
        wantWide = true;
        return Action::Present;
    }

    Action restoreWindow(const WindowState &s, long long now) {
        // Warnings can overlap and outlast the restore timeout. Start
        // a fresh retry budget when the last one clears.
        if (rightOpened && s.needsCluster()) deadline = 0;
        else if (!deadline) deadline = now + restoreTimeoutMs;
        if (deadline && now >= deadline) {
            cancelRestore();
            return Action::Idle;
        }
        if (rightOpened && !s.active) {
            // Never reselect after a swipe closed the window. Allow a camera
            // signal just after foreground loss to restart the sequence.
            rightSince = -1;
            if (now - lastForeground > foregroundGraceMs) cancelRestore();
            return Action::Idle;
        }
        if (rightOpened) lastForeground = now;
        if (!canShowRight(s)) {
            rightSince = -1;
            return Action::Idle;
        }
        if (!s.active) {
            if (now < retry) return Action::Idle;
            retry = now + 1800;
            return Action::Select;
        }
        // Activation precedes the slide-in animation. Only time a fully
        // open, uncovered right-hand window, never the Select request.
        if (!s.settled || s.wide) {
            rightSince = -1;
            return s.wide && s.settled ? shrink(now) : Action::Idle;
        }
        if (restore == Restore::Right) {
            cancelRestore();
            rememberForeground(s, now);
            return Action::Idle;
        }
        if (!rightOpened) {
            rightOpened = true;
            lastForeground = now;
            deadline = s.needsCluster() ? 0 : now + restoreTimeoutMs;
        }
        // A warning can outlast the reverse camera. Keep the right window
        // open, but do not start its five-second countdown yet.
        if (s.needsCluster()) return Action::Idle;
        if (rightSince < 0) rightSince = now;
        if (now - rightSince < rightWindowMs || !fullWidthGear(s.gear)) return Action::Idle;
        return expand();
    }

public:
    // QtCar puts the content back in the app window when it is hidden.
    // A temporary loss of foreground doesn't change the user's layout.
    // Preserve an existing wide surface until re-open, unless something
    // actually requires the right-hand view (camera, warning or shift).
    bool keepFullSurface(const WindowState &s) const {
        return wantWide && restore == Restore::Off && !camera && !reversing &&
               !s.needsCluster() && !s.otherApp && fullWidthGear(s.gear) &&
               !s.presented && (!s.active || !s.settled || !s.allowed || s.covered);
    }

    void presentationFailed() {
        wantWide = false;
        cancelRestore();
    }

    unsigned flags(const WindowState &s) const {
        unsigned result = ALLPLAY_CONTROLS;
        if (s.wide) result |= ALLPLAY_WIDE;
        if (canExpand(s)) result |= ALLPLAY_CAN_EXPAND;
        return result;
    }

    void cameraShown(const WindowState &s, long long now) {
        if (camera) return;
        interrupted(s, now);
        camera = true;
    }

    void cameraDismissed(long long now) {
        if (!camera) return;
        camera = false;
        if (!reversing) resetTimers(now);
    }

    Action update(const WindowState &s, unsigned request, long long now) {
        if (s.otherApp) {
            cancelRestore();
            wantWide = false;
        }
        // Reverse gear and the camera popup may arrive in either order.
        const bool mustHide = s.gear == Gear::Reverse;
        if (!reversing && mustHide) {
            if (!camera) interrupted(s, now);
            reversing = true;
        } else if (reversing && !mustHide && s.gear != Gear::Unknown) {
            reversing = false;
            if (!camera) resetTimers(now);
        }
        if (!fullWidthGear(s.gear)) wantWide = false;
        if (camera || reversing) {
            if (restore != Restore::Off && s.active && now >= retry) {
                retry = now + 1000;
                return Action::Dismiss;
            }
            if (!camera && restore == Restore::Off && s.active && s.wide) return shrink(now);
            return Action::Idle;
        }

        // Honor a manual shrink even if a warning arrives in the same tick.
        if (request == ALLPLAY_SHRINK && s.active && canShowRight(s)) {
            cancelRestore();
            wantWide = false;
            return s.wide || s.presented ? Action::Shrink : Action::Idle;
        }
        // Driver alerts and parking assistance share one uninterrupted
        // hold. Turn cameras stay above the app at either width.
        if (s.needsCluster()) {
            if (s.active && (s.wide || s.presented || wantWide)) {
                if (restore == Restore::Off) {
                    restore = Restore::Full;
                    resetTimers(now);
                    rightOpened = true; // never reselect after a manual swipe
                    lastForeground = now;
                }
                wantWide = false;
            }
            if (restore == Restore::Full) rightSince = -1;
            if (s.active && (s.wide || s.presented)) return Action::Shrink;
        }

        // Give the camera a chance to appear even on a direct P → D shift.
        if (restore == Restore::Off && lastPark &&
            (lastWide || wantWide) && now - lastForeground <= foregroundGraceMs &&
            (s.gear == Gear::Drive || s.gear == Gear::Neutral))
            interrupted(s, now);
        if (s.active && s.settled && s.gear != Gear::Unknown && restore == Restore::Off)
            rememberForeground(s, now);

        if (s.active && s.wide && !fullWidthGear(s.gear)) return shrink(now);
        if (request == ALLPLAY_EXPAND && !s.wide && s.settled && canExpand(s))
            return expand();
        if (restore != Restore::Off) return restoreWindow(s, now);
        if (canExpand(s) && s.settled && !s.presented) {
            if (s.wide) {
                // The host can restore its own maximized window. Release
                // it first so QtCar brings back the cluster and status row.
                wantWide = true;
                return shrink(now);
            }
            if (wantWide) return Action::Present;
        }
        return Action::Idle;
    }
};
} // namespace allplay
