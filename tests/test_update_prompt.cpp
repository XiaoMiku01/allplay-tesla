#include "update_prompt.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#if !defined(ROOTD_STATE_TEST) || defined(NDEBUG)
#error This test requires assertions and a relative rootd state path
#endif

namespace {
constexpr char path[] = "allplay-rootd.state";

void publish(const char *line) {
    FILE *file = std::fopen("next", "w");
    assert(file && std::fputs(line, file) >= 0 && std::fclose(file) == 0);
    assert(std::rename("next", path) == 0);
}

bool allowed(int scheduled = 0, int mandatory = 0) {
    return allplay::update_prompt::shouldSuppress([=](const char *key) {
        if (!std::strcmp(key, "GUI_softwareUpdateScheduled")) return scheduled;
        if (!std::strcmp(key, "GUI_softwareUpdateUndismissable")) return mandatory;
        return -1;
    });
}
} // namespace

int main() {
    using allplay::update_prompt::matches;
    assert(matches("SoftwareUpdatePopup"));
    assert(!matches(nullptr) && !matches("PopupView") && !matches("CameraPopupV2"));
    assert(!matches("SoftwareUpdatePopupV2") && !matches("SoftwareInstallPopup"));
    assert(!matches("AutoScheduleReminderPopup") && !matches("EarlyReleaseSoftwareUpdatePopup"));

    char dir[] = "/tmp/allplay-update-prompt-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    assert(!allowed());
    publish("v2 1 1 0 -1 0 0\n");
    assert(!allowed());
    publish("v3 1 1 0 -1 0 0 1\n");
    assert(allowed());
    publish("v5 1 1 0 -1 0 0 0 0 0\n");
    assert(!allowed());
    publish("v5 1 1 0 -1 0 0 1 0 0\n");
    assert(allowed());
    assert(!allowed(1, 0) && !allowed(0, 1));
    assert(!allowed(-1, 0) && !allowed(0, -1));
    publish("v5 1 1 0 -1 0 0 -1 0 0\n");
    assert(!allowed());
    publish("v5 1 1 0 -1 0 0 1\n");
    assert(!allowed());
    assert(unlink(path) == 0 && chdir("/") == 0 && rmdir(dir) == 0);
}
