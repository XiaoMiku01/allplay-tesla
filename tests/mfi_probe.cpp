// Optional vehicle diagnostic. No file fallback or external challenge input.
#include "mfi_device.h"
#include <chrono>
#include <cstdio>

int main() {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    bool hardware = false;
    auto identity = allplay::selectMfiIdentity(allplay::openVehicleMfiBus(), {}, hardware);
    auto ms = duration_cast<milliseconds>(steady_clock::now() - start).count();
    std::printf("MFi chip verification %s (%zu certificate bytes, %lld ms)\n",
                hardware ? "passed" : "failed", identity ? identity->certificate().size() : 0,
                static_cast<long long>(ms));
    return hardware ? 0 : 1;
}
