#pragma once

namespace allplay {
namespace driver_alerts {
// QtCar ClusterFSDMessage sets the image flag for the wheel (normal or
// red) and warning icon. Primary text alone also covers routine maneuvers.
constexpr char alertImage[] = "GUI_showingAlertImageContextMessage";
constexpr char takeover[] = "GUI_autopilotNotificationTakeover";
constexpr char takeoverNow[] = "GUI_centerDisplayTakeOverNow";
constexpr char handsOn[] = "DAS_autopilotHandsOnState";
constexpr char forwardCollision[] = "DAS_longCollisionWarning";
constexpr char distraction[] = "APP_ADDWSystemStatus";
constexpr char drowsiness[] = "APP_DDAWSystemStatus";
constexpr char distractionEnabled[] = "GUI_driverDistractionWarningEnabled";
constexpr char drowsinessEnabled[] = "GUI_driverDrowsinessWarningEnabled";
constexpr const char *watched[] = {
    alertImage, takeover, takeoverNow, handsOn, forwardCollision, distraction, drowsiness,
    distractionEnabled, drowsinessEnabled
};

// CollisionWarningNameMap on both supported hosts. Include CutInVehicle (7)
// even though the chime table skips it. None (0), reserved and SNA (15) are idle.
constexpr bool collisionActive(int value) {
    return value >= 1 && value <= 12;
}

// Read current indicators independently. A takeover can outlive ActiveFsd.
// Missing/invalid data is -1. Only an explicit preference off suppresses
// the corresponding standalone distraction or drowsiness warning.
template<class Read> bool active(Read read) {
    if (collisionActive(read(forwardCollision))) return true;
    if (read(alertImage) == 1 || read(takeover) == 1 || read(takeoverNow) == 1) return true;
    switch (read(handsOn)) {
    case 3:          // visual
    case 4: case 5:  // chimes
    case 6: case 7:  // slowing, struck out
    case 9: case 10: // escalated chimes
        return true;
    default: break;  // Includes NotDetected (2), Suspended (8) and SNA.
    }
    return (read(distraction) == 2 && read(distractionEnabled) != 0) ||
           (read(drowsiness) == 1 && read(drowsinessEnabled) != 0);
}
} // namespace driver_alerts
} // namespace allplay
