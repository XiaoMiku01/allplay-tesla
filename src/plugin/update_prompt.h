#pragma once
#include "rootd_state.h"
#include <cstring>

namespace allplay::update_prompt {
constexpr char scheduled[] = "GUI_softwareUpdateScheduled";
constexpr char mandatory[] = "GUI_softwareUpdateUndismissable";
constexpr char statusIcon[] = "SCHEDULE_statusIcon";
constexpr char mapUpdate[] = "GUI_softwareUpdateIsMapUpdate";
constexpr char gameUpdate[] = "GUI_softwareUpdateIsGameUpdate";

// software_update.uiml uses SoftwareInstallPopup for countdown and
// failure. Never match a base class or a translated title.
inline bool matches(const char *type) {
    return type && !std::strcmp(type, "SoftwareUpdatePopup");
}

struct Suppression {
    bool prompt;
    bool status;
};

template<class Read> Suppression suppression(int icon, Read flag) {
    RootdState state;
    if (!rootd_state_read(nullptr, &state) || state.va_block != 1 || flag(mandatory) != 0)
        return {};
    // ScheduleStatusBarItem uses both clocks for software updates, but
    // shares the two download frames with maps and games. Keep the actual
    // appointment screen accessible even when its clock is hidden.
    const bool alarm = icon == 1 || icon == 2;
    const bool download = (icon == 3 || icon == 4) &&
                          flag(mapUpdate) == 0 && flag(gameUpdate) == 0;
    return {flag(scheduled) == 0, alarm || download};
}
} // namespace allplay::update_prompt
