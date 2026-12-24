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

auto suppression(int icon, int scheduled = 0, int mandatory = 0, int map = 0, int game = 0) {
    return allplay::update_prompt::suppression(icon, [=](const char *key) {
        if (!std::strcmp(key, "GUI_softwareUpdateScheduled")) return scheduled;
        if (!std::strcmp(key, "GUI_softwareUpdateUndismissable")) return mandatory;
        if (!std::strcmp(key, "GUI_softwareUpdateIsMapUpdate")) return map;
        if (!std::strcmp(key, "GUI_softwareUpdateIsGameUpdate")) return game;
        return -1;
    });
}

bool allowed(int scheduled = 0, int mandatory = 0) {
    return suppression(1, scheduled, mandatory).prompt;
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
    assert(!allowed() && !suppression(1).status);
    publish("v2 1 1 0 -1 0 0\n");
    assert(!allowed());
    publish("v3 1 1 0 -1 0 0 1\n");
    assert(allowed());
    publish("v5 1 1 0 -1 0 0 0 0 0\n");
    assert(!allowed() && !suppression(3).status);
    publish("v5 1 1 0 -1 0 0 1 0 0\n");
    assert(allowed());
    assert(!allowed(1, 0) && !allowed(0, 1));
    assert(!allowed(-1, 0) && !allowed(0, -1));
    assert(suppression(1).status);
    assert(suppression(2, 1).status && !suppression(2, 1).prompt);
    assert(!suppression(1, 0, 1).status && !suppression(1, 0, -1).status);
    assert(!suppression(-1).status && !suppression(0).status && !suppression(5).status);
    for (int icon = 3; icon <= 4; ++icon) {
        assert(suppression(icon).status);
        assert(!suppression(icon, 0, 0, 1).status);
        assert(!suppression(icon, 0, 0, 0, 1).status);
        assert(!suppression(icon, 0, 0, -1).status);
    }
    publish("v5 1 1 0 -1 0 0 -1 0 0\n");
    assert(!allowed());
    publish("v5 1 1 0 -1 0 0 1\n");
    assert(!allowed());
    assert(unlink(path) == 0 && chdir("/") == 0 && rmdir(dir) == 0);
}
