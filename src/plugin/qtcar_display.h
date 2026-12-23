#pragma once

namespace allplay {
enum class ScreenState { Unknown, Inactive, Ready };

namespace qtcar_display {
constexpr char display[] = "CD_displayState";
constexpr char ready[] = "GUI_allReady";
constexpr char intro[] = "GUI_introVideoPlaying";
constexpr char splash[] = "GUI_splashVideoActivelyPlaying";
constexpr const char *watched[] = {display, ready, intro, splash};

// 200.11 DisplayStateManager. A powered panel can still be displaying
// the lock screen, sentry or charging UI. Dimming is not a new entry.
template<class Read> ScreenState state(Read read) {
    const auto gui = read(ready);
    if (gui == 0 || read(intro) == 1 || read(splash) == 1)
        return ScreenState::Inactive;
    switch (read(display)) {
    case 0:  // off
    case 5:  // charging
    case 6:  // locked
    case 7:  // sentry
    case 8:  // dog mode
    case 10: // user nearby reminder
        return ScreenState::Inactive;
    case 2:  // accessory
    case 3:  // on
    case 4:  // driving
        return gui == 1 ? ScreenState::Ready : ScreenState::Unknown;
    default:
        return ScreenState::Unknown;
    }
}
} // namespace qtcar_display
} // namespace allplay
