#pragma once

#include "location.h"
#include "steering_controls.h"
#include "vehicle_bus.h"
#include <cstdint>

namespace allplay {

// Both endpoints run on the same Linux host. No global X properties,
// on-disk location history, or changes to the viewer's touch protocol.
struct VehicleState {
    int8_t rightHandDrive = -1, night = -1; // -1 means no valid observation
    LocationFix fix;
    VehicleStatus status;
    VehicleMotion motion;
};

struct VehicleMessage {
    enum Kind : uint8_t { State, Key } kind = State;
    WheelAction action = WheelAction::Previous;
    bool down = false;
    VehicleState state;
};

class VehicleLink {
public:
    VehicleLink() = default;
    ~VehicleLink();
    VehicleLink(const VehicleLink &) = delete;
    VehicleLink &operator=(const VehicleLink &) = delete;

    // Qt thread. A new status packet requests one sample.
    bool pollHost();
    bool publish(const VehicleState &state);
    bool key(WheelAction action, bool down);
    uint64_t session() const { return generation; }
    bool ownsMedia() const { return captured; }
    bool promptPlaying() const { return prompt; }
    bool wantsLocation() const { return generation && location; }
    uint32_t requestedStatus() const { return generation ? fields : 0; }
    bool wantsMotion() const { return generation && motion; }
    PhoneState phoneState() const { return generation ? phone : PhoneState::None; }

    // A previously connected phone can briefly lose its event socket
    // without ending projection. Never replay gestures across that gap.
    void request(uint64_t current, bool gps, bool projecting = false, uint32_t status = 0,
                 bool playing = false, bool speed = false, PhoneState call = PhoneState::None);
    bool receive(VehicleMessage &message);
    bool linked() const { return epoch && bus && bus->epoch() == epoch; }
    bool ready() const { return confirmed && linked(); }

private:
    std::unique_ptr<VehicleBus> bus;
    uint64_t epoch = 0;
    bool attach(bool gui);
    uint64_t generation = 0;
    bool location = false, captured = false, confirmed = false, prompt = false;
    bool motion = false;
    PhoneState phone = PhoneState::None;
    uint32_t fields = 0;
    int64_t lastSeen = 0, nextAttempt = 0;
    void reset();
    bool transmit(const VehicleMessage &message);
};
} // namespace allplay
