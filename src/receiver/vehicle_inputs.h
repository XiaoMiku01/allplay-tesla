#pragma once

#include "airplay/server.h"
#include "audio_output.h"
#include "vehicle_link.h"
#include "park_video.h"
#include <atomic>
#include <chrono>
#include <mutex>

namespace allplay {

// Pump owns the transport. The /info and location workers only read snapshots.
// Construct before Receiver so its callbacks remain valid through stop().
class VehicleInputs {
    using Clock = std::chrono::steady_clock;
    VehicleLink link;
    std::atomic<bool> rhd{false};
    std::mutex mutex;
    Clock::time_point requested{}, sampled{};
    Clock::time_point statusRequested{};
    uint32_t fields = 0;
    Clock::time_point motionRequested{};
    MotionBatch samples;
    std::atomic<PhoneState> phone{PhoneState::None};
    bool phoneDown = false;
    core::MediaKey phoneKey = core::MediaKey::PhoneEnd;
    LocationFix latest;
    // Count only snapshots received while GPS was requested. Keep throttles
    // across link resets so a missing GUI cannot flood the receiver log.
    enum class GpsRead { Waiting, Missing, Stale, Ready, Count };
    Clock::time_point nextGpsLog[static_cast<unsigned>(GpsRead::Count)]{};
    unsigned gpsSnapshots = 0, fixSnapshots = 0;
    VehicleStatus status;
    uint64_t generation = 0;
    int night = -1;
    bool mediaDown = false, voiceDown = false;
    std::shared_ptr<ParkVideo> player;
    bool viewVisible = false, parkKeyDown = false;
    uint64_t parkedSince = 0, permit = 0;
    void revokePark();
    void observePark(const VehicleMotion &motion);

    void clear();
public:
    PromptActivity prompt;
    void configure(core::airplay::ReceiverConfig &config);
    void poll(core::airplay::Receiver &receiver);
    void parkView(bool visible);
    uint64_t parkDeadline() const { return permit; }
    bool ready() const { return link.ready(); }
};
} // namespace allplay
