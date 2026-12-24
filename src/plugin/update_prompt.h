#pragma once
#include "rootd_state.h"
#include <cstring>

namespace allplay::update_prompt {
constexpr char scheduled[] = "GUI_softwareUpdateScheduled";
constexpr char mandatory[] = "GUI_softwareUpdateUndismissable";

// software_update.uiml uses SoftwareInstallPopup for countdown and
// failure. Never match a base class or a translated title.
inline bool matches(const char *type) {
    return type && !std::strcmp(type, "SoftwareUpdatePopup");
}

template<class Read> bool shouldSuppress(Read flag) {
    // The same scheduler also manages an existing appointment. Leave that
    // screen and mandatory prompts alone, including unknown host states.
    RootdState state;
    return rootd_state_read(nullptr, &state) && state.va_block == 1 &&
           flag(scheduled) == 0 && flag(mandatory) == 0;
}
} // namespace allplay::update_prompt
