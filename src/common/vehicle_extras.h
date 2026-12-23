#pragma once

#include "vehicle_link.h"
#include <algorithm>
#include <cmath>

namespace allplay {

// Called on the QtCar GUI thread with a fresh, initially unknown snapshot.
template<class Model>
void sampleExtras(Model &model, VehicleState &state, bool motion, uint32_t fields) {
    if (motion) {
        // GPSThread::currentSpeedMpS converts this value from mph
        // regardless of the user-selected display units. Direction is separate.
        const double mph = model.number("VAPI_vehicleSpeed");
        if (mph >= 0 && mph <= 250) state.motion.speedMps = mph * 0.44704;
        const double shift = model.number("VAPI_shiftState");
        // Same enum as layout_controller.cpp. Invalid and SNA stay unknown.
        if (shift == 1) state.motion.gear = 'P';
        else if (shift == 2) state.motion.gear = 'R';
        else if (shift == 3) state.motion.gear = 'N';
        else if (shift == 4) state.motion.gear = 'D';
    }

    if (!(fields & (energyFields | warningFields | maxRangeField))) return;
    auto &status = state.status;
    const double soc = model.number("VAPI_usableBatteryLevel");
    const bool validSoc = soc >= 0 && soc <= 100;
    // Derived warning, using DiPlay's default threshold. No dedicated
    // Tesla low-range indicator was identified in the reference data model.
    if ((fields & warningFields) && validSoc) status.rangeWarning = soc <= 20.0;

    if (fields & energyFields) {
        if (validSoc) status.socPercent = soc;
        status.charging = model.flag("VAPI_isCharging");
        // These three kWh readings come from the same EnergyModelUtils
        // pack model. Express both Wh values above the reserved buffer.
        const double full = model.number("VAPI_fullPackEnergykWh");
        const double buffer = model.number("VAPI_energyBufferkWh");
        const double current = model.number("VAPI_currentEnergykWh");
        if (buffer >= 0 && buffer < full && full <= 300) {
            status.capacityWh = (full - buffer) * 1000.0;
            if (current >= 0 && current <= full)
                status.energyWh = std::max(0.0, current - buffer) * 1000.0;
        }
    }

    if (fields & maxRangeField) {
        // Estimate the full range from rated miles and usable SOC. At low
        // SOC avoid amplifying rounding error and use the rated label range.
        double km = LocationFix::missing;
        if (validSoc && soc >= 20.0 && status.rangeKm > 0)
            km = status.rangeKm * 100.0 / soc;
        if (!(km > 0 && km <= 3000)) km = model.number("VAPI_stickerRange") * 1.609344;
        if (km > 0 && km <= 3000 && !(km < status.rangeKm)) status.maxRangeKm = km;
    }
}

} // namespace allplay
