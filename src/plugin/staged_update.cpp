#include "staged_update.h"
#include "qtcar_inputs.h"
#include "update_prompt.h"
#include <QtCore/QCoreApplication>
#include <atomic>
#include <cstdio>
#include <dlfcn.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

class SoftwareUpdateManager {
public:
    static SoftwareUpdateManager *instance();
    int checkSentinelFileName(std::string);
    void checkForStagedIndicatorFile();
};

class VersionInfoAndReleaseNotes {
public:
    // Spelling as exported by the 200.11 GUI.
    bool shouldRequestCurrentServiceFirmare() const;
};

namespace allplay {
namespace {
// LoadPlugin supplies the base of the object whose GNU Build ID it verified.
constexpr std::string_view supportedGui = "c21fcac2164ca9884cc31bef9b8083fc172442c0";
enum class Check { Staged, SoftwarePage };
unsigned users = 0; // View lifetime and rescans run on the Qt thread.
bool stagedBound = false, pageBound = false;
std::atomic<bool> enabled{false}, masked{false};

int readStaged(SoftwareUpdateManager *manager, std::string folder) {
    // The plugin's own reference still calls the original reader. Let it
    // parse the file and populate the manager's metadata exactly once.
    const int result = manager->checkSentinelFileName(std::move(folder));
    if (!enabled) return result;
    const int filtered = update_prompt::stagedResult(result);
    if (filtered != result) masked = true;
    return filtered;
}

// onAboutControlsPanelShown asks this before showing the spinner or
// issuing check_for_firmware_update. Leave the last real check time alone.
bool shouldQueryFirmware(const VersionInfoAndReleaseNotes *view) {
    return !enabled && view->shouldRequestCurrentServiceFirmare();
}

bool bindCheck(std::uintptr_t gui, Check check, bool install) {
    if (supportedGui != ALLPLAY_QTCAR_GUI_BUILD_ID || !gui || sysconf(_SC_PAGESIZE) != 4096)
        return false;
    // 200.11 uses BIND_NOW and RELRO. Change just the verified data slot,
    // never executable memory or another plugin's binding.
    const bool staged = check == Check::Staged;
    const auto address = gui + (staged ? 0x531e788 : 0x53411f0);
    auto *slot = reinterpret_cast<std::uintptr_t *>(address);
    const auto reader = gui + (staged ? 0x2a9f6e0 : 0x3e92700);
    const auto filter = staged ? reinterpret_cast<std::uintptr_t>(&readStaged)
                               : reinterpret_cast<std::uintptr_t>(&shouldQueryFirmware);
    auto expected = install ? reader : filter;
    if (__atomic_load_n(slot, __ATOMIC_ACQUIRE) != expected) return false;
    auto *page = reinterpret_cast<void *>(address & ~std::uintptr_t(4095));
    if (mprotect(page, 4096, PROT_READ | PROT_WRITE)) {
        // If the host denies detachment, the disabled reader must remain
        // callable even after the view's library handle is released.
        if (!install) {
            Dl_info info{};
            if (dladdr(reinterpret_cast<void *>(filter), &info) && info.dli_fname)
                dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD);
        }
        return false;
    }
    const bool changed = __atomic_compare_exchange_n(slot, &expected, install ? filter : reader,
                                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (!mprotect(page, 4096, PROT_READ)) return changed;
    if (install && changed) {
        expected = filter;
        __atomic_compare_exchange_n(slot, &expected, reader, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (mprotect(page, 4096, PROT_READ)) std::perror("AllPlay: restoring QtCar update check page");
    return !install && changed;
}
} // namespace

void StagedUpdateFilter::sync(bool on) {
    if (requested == on) return;
    requested = on;
    if (on) {
        if (++users != 1) return;
        // Each check can fall back independently on a binding mismatch.
        stagedBound = bindCheck(gui, Check::Staged, true);
        pageBound = bindCheck(gui, Check::SoftwarePage, true);
        if (!stagedBound)
            std::fputs("AllPlay: staged reader unavailable, keeping native scan\n", stderr);
        if (!pageBound)
            std::fputs("AllPlay: software page check unavailable, keeping native query\n", stderr);
        enabled = stagedBound || pageBound;
        // QtCar usually scanned before the view was loaded. Do not create
        // an update manager in an uninitialised host.
        if (!stagedBound || !readQtCarValue(update_prompt::available).toBool()) return;
    } else {
        if (--users) return;
        enabled = false;
        if (pageBound && !bindCheck(gui, Check::SoftwarePage, false))
            std::fputs("AllPlay: could not detach software page check\n", stderr);
        if (stagedBound && !bindCheck(gui, Check::Staged, false))
            std::fputs("AllPlay: could not detach staged reader\n", stderr);
        if (!masked.exchange(false) || QCoreApplication::closingDown()) return;
    }
    // Re-evaluate current files, including a package removed while hidden.
    if (auto *manager = SoftwareUpdateManager::instance())
        manager->checkForStagedIndicatorFile();
}

StagedUpdateFilter::~StagedUpdateFilter() {
    sync(false);
}
} // namespace allplay
