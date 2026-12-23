#pragma once

#include "phone_state.h"

class QObject;

namespace allplay {

enum class WheelAction { Previous, Next, PlayPause, Voice, PhoneAccept, PhoneEnd };
using WheelSend = bool (*)(void *, WheelAction, bool down);

// Call on QtCar's GUI thread. The parent owns the returned controller.
QObject *installSteeringControls(QObject *parent, WheelSend send, void *opaque);
void setSteeringConnected(QObject *controls, bool connected, bool promptPlaying = false,
                          PhoneState phone = PhoneState::None);

} // namespace allplay
