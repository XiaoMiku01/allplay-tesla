#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace allplay {
// One private connection per endpoint. No D-Bus work in the Qt or video loop.
class VehicleBus {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    explicit VehicleBus(bool gui);
    ~VehicleBus();
    // A new worker connection is a new generation even when both PIDs survive.
    uint64_t epoch() const;
    bool send(uint64_t epoch, const void *packet, size_t size);
    int read(uint64_t epoch, void *packet, size_t size);
};
} // namespace allplay
