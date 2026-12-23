#pragma once

#include "iap2/wire.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace allplay {

// One instance per iAP link. Only tests supply an in-memory diagnostic
// sink. Neither production link records navigation data.
class RouteGuidance {
public:
    static constexpr uint16_t component = 42, capacity = 512;
    static constexpr uint16_t start = 0x5200, state = 0x5201, maneuver = 0x5202,
                              stop = 0x5203, lanes = 0x5204;
    static core::iap2::Params display();
    static core::iap2::Params request();

    using Sink = std::function<void(const std::string&)>;
    explicit RouteGuidance(bool projection, Sink sink = {});
    void reset(uint64_t now, bool enabled);
    void waiting(uint64_t now, bool identified);
    void subscribed(uint64_t now);
    void receive(uint16_t id, const std::vector<uint8_t>& body, uint64_t now);
    void tick(uint64_t now);
    void finish(uint64_t now);
    bool active() const { return subscribed_; }

private:
    using Fields = std::vector<core::iap2::Param>;
    std::string prefix(uint64_t now) const;
    void emit(uint64_t now, const std::string& message);
    void trace(uint16_t id, const std::vector<uint8_t>& body, const Fields& fields,
               bool parsed, uint64_t now);
    void summary(uint64_t now, const char* reason);
    void boundary(uint64_t now, const char* reason);
    void update(const Fields&, uint64_t now);
    void turn(const Fields&, uint64_t now);
    void lane(const Fields&, uint64_t now);
    std::string coverage() const;

    const bool projection_;
    Sink sink_;
    unsigned session_;
    bool subscribed_ = false, quiet_ = false, pending_ = false;
    uint64_t startMs_ = 0, lastTurnMs_ = 0, sequence_ = 0;
    bool amap_ = false;
    unsigned updates_ = 0, turns_ = 0, lanes_ = 0, bad_ = 0, extensions_ = 0;
    unsigned burst_ = 0, compared_ = 0, changed_ = 0, repeats_ = 0, skipped_ = 0;
    std::optional<uint16_t> count_;
    std::optional<uint8_t> state_;
    std::optional<size_t> destination_, source_;
    std::map<uint16_t, size_t> seen_, previous_;
};

} // namespace allplay
