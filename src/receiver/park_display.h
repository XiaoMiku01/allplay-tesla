#pragma once

#include "park_player.h"
#include "vehicle_inputs.h"
#include "native_video.h"
#include <string_view>

namespace allplay {
class ParkDisplay {
    struct Surface;
    std::unique_ptr<Surface> surface;
    std::shared_ptr<ParkPlayer> player;
    VehicleInputs& inputs;
    NativeVideo& output;
    uint64_t visibleUntil = 0;
public:
    ParkDisplay(std::shared_ptr<ParkPlayer>, VehicleInputs&, NativeVideo&);
    ~ParkDisplay();
    bool action(std::string_view key, int a, int b);
    bool update();
};
}
