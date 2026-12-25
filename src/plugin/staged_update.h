#pragma once
#include <cstdint>

namespace allplay {
// One controller per AllPlay view. The staged scan and software page
// request share the ordinary OTA switch on the verified 200.11 GUI.
class StagedUpdateFilter {
public:
#ifdef ALLPLAY_QTCAR_2026_2_11
    explicit StagedUpdateFilter(std::uintptr_t) {}
#else
    explicit StagedUpdateFilter(std::uintptr_t guiBase) : gui(guiBase) {}
    StagedUpdateFilter(const StagedUpdateFilter &) = delete;
    StagedUpdateFilter &operator=(const StagedUpdateFilter &) = delete;
    ~StagedUpdateFilter();
    void sync(bool enabled);

private:
    const std::uintptr_t gui;
    bool requested = false;
#endif
};
} // namespace allplay
