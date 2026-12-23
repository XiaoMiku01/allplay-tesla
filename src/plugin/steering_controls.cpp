// Private QtCar ABI. LoadPlugin verifies the exact GUI build first.
#include "steering_controls.h"
#include "qtcar_inputs.h"
#include <QtCore/QElapsedTimer>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QVariant>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstring>

class RealDataValue;
class BoolDataValue;
extern RealDataValue GUI_audioVolume, GUI_navAudioVolume;
extern BoolDataValue GUI_muteAudioRequest, GUI_muteNavVolume;

class SteeringWheelControlsManager {
public:
    static QObject *instance();
};
class VoiceControlHandler {
public:
    static QObject *instance();
};

// On this x86-64 build the embedded listeners have no QObject parent or
// public accessor. Verify their vtable address points before using Qt APIs.
extern const void *const wheelListenerVtable[] asm("_ZTV27SteeringWheelButtonListener");

namespace allplay {
namespace {

enum Button { Top, Bottom, Middle, Voice, ButtonCount };
constexpr unsigned buttonOffset[ButtonCount] = {
    ALLPLAY_BUTTON_TOP_OFFSET, ALLPLAY_BUTTON_BOTTOM_OFFSET,
    ALLPLAY_BUTTON_MIDDLE_OFFSET, ALLPLAY_BUTTON_VOICE_OFFSET
};
constexpr unsigned volumeSourceOffset = ALLPLAY_VOLUME_SOURCE_OFFSET;

// The native manager keeps the wheel's target and limits together. Leave
// its scroll listener, count, native adjustVolume() and global NAV state alone.
struct VolumeTarget {
    RealDataValue *level;
    BoolDataValue *mute;
    double step, minimum, maximum;
    int source;
};
constexpr unsigned targetOffset = ALLPLAY_VOLUME_TARGET_OFFSET;
static_assert(targetOffset + offsetof(VolumeTarget, source) == volumeSourceOffset);
// No trailing padding: only the fields assigned by updateVolumeSource().
constexpr size_t targetBytes = offsetof(VolumeTarget, source) + sizeof(int);

QObject *listener(QObject *manager, Button button) {
    auto *member = reinterpret_cast<unsigned char *>(manager) + buttonOffset[button];
    const void *vptr;
    std::memcpy(&vptr, member, sizeof(vptr));
    if (vptr != wheelListenerVtable + 2) return nullptr;
    auto *obj = reinterpret_cast<QObject *>(member);
    return obj->inherits("SteeringWheelButtonListener") && obj->thread() == manager->thread()
        ? obj : nullptr;
}

struct MediaBinding {
    Button button;
    const char *event;
    const char *nativeSlot;
    WheelAction action;
    bool onHold = false;
};

// A long gesture emits held() and releasedAfterHold(), never released().
// Capture the favorite slots too, otherwise a hold still changes native media.
const MediaBinding media[] = {
    {Top,    SIGNAL(released()), SLOT(mediaTrackPrev()),    WheelAction::Previous},
    {Top,    SIGNAL(held()),     SLOT(mediaFavoritePrev()), WheelAction::Previous, true},
    {Bottom, SIGNAL(released()), SLOT(mediaTrackNext()),    WheelAction::Next},
    {Bottom, SIGNAL(held()),     SLOT(mediaFavoriteNext()), WheelAction::Next, true},
    {Middle, SIGNAL(released()), SLOT(mediaPlayPause()),   WheelAction::PlayPause}
};
constexpr int mediaCount = sizeof(media) / sizeof(media[0]);
enum ExtraEvent { VoicePress = mediaCount, VoiceHeld, VoiceRelease, TopPress, BottomPress, EventCount };

bool zeroMode(const char *name, const char *label) {
    const QVariant v = readQtCarValue(name);
    bool ok = false;
    const int value = v.toInt(&ok);
    return ok ? value == 0 : v.toString() == QLatin1String(label);
}

class SteeringControls final : public QObject {
    WheelSend send;
    void *opaque;
    QPointer<QObject> manager, voice;
    QPointer<QObject> buttons[ButtonCount];
    int captured = 0;
    bool promptSelected = false;
    PhoneState phone = PhoneState::None;
    enum class Hold { Ignore, Media, Phone };
    Hold hold[2] = {Hold::Ignore, Hold::Ignore};
    bool phoneButtons = false;
    enum class VoiceGesture { Idle, Pending, Siri, Native };
    VoiceGesture gesture = VoiceGesture::Idle;
    enum class State { Idle, Waiting, MediaOnly, Ready };
    State state = State::Idle;
    QElapsedTimer lastAttempt;

    void transition(State next) {
        if (state == next) return;
        state = next;
        switch (next) {
        case State::Idle:
            std::fputs("AllPlay: steering control returned to QtCar\n", stderr);
            break;
        case State::Waiting:
            std::fputs("AllPlay: steering connections unavailable, retaining QtCar controls and retrying\n", stderr);
            break;
        case State::MediaOnly:
            std::fputs("AllPlay: steering media connected, voice unavailable, retrying voice\n", stderr);
            break;
        case State::Ready:
            std::fputs("AllPlay: steering media and voice connected (tap=QtCar hold=Siri)\n", stderr);
            break;
        }
    }

    // Same direct Qt 4 method-index dispatch as LayoutController. Only
    // connect on the GUI thread, so no queued events can outlive the session.
    bool observe(Button button, const char *signature, int id) {
        auto *obj = buttons[button].data();
        if (!obj) return false;
        const int index = obj->metaObject()->indexOfSignal(signature);
        return index >= 0 && QMetaObject::connect(obj, index, this,
            QObject::staticMetaObject.methodCount() + id, Qt::DirectConnection, nullptr);
    }

    bool captureMedia() {
        manager = SteeringWheelControlsManager::instance();
        if (!manager || manager->thread() != thread() ||
            !manager->inherits("SteeringWheelControlsManager")) return false;
        for (Button button : {Top, Bottom, Middle})
            buttons[button] = listener(manager, button);

        for (const auto &binding : media) {
            // Skip the Qt SIGNAL prefix for indexOfSignal().
            if (!observe(binding.button, binding.event + 1, captured) ||
                !QObject::disconnect(buttons[binding.button], binding.event,
                                     manager, binding.nativeSlot)) return false;
            ++captured;
        }
        // A held() signal alone cannot establish whether the user pressed
        // the button before the call arrived. Keep media if observation fails.
        phoneButtons = observe(Top, "pressed()", TopPress) &&
                       observe(Bottom, "pressed()", BottomPress);
        if (!phoneButtons)
            std::fputs("AllPlay: steering call gestures unavailable\n", stderr);
        return true;
    }

    bool captureVoice() {
        // Voice is optional. QtCar already selects the correct physical key
        // for this steering wheel, including the dedicated voice button.
        buttons[Voice] = listener(manager, Voice);
        if (!buttons[Voice]) return false;
        auto *handler = VoiceControlHandler::instance();
        if (!handler || handler->thread() != thread() || !handler->inherits("VoiceControlHandler"))
            return false;
        if (!observe(Voice, "released()", VoiceRelease) ||
            !observe(Voice, "releasedAfterHold()", VoiceRelease) ||
            !observe(Voice, "releasedAfterDoublePress()", VoiceRelease) ||
            !observe(Voice, "held()", VoiceHeld) ||
            !observe(Voice, "pressed()", VoicePress)) {
            if (buttons[Voice]) QObject::disconnect(buttons[Voice], nullptr, this, nullptr);
            return false;
        }
        voice = handler;
        return true;
    }

    void pressVoice() {
        // Leave released() -> voiceButtonPressed() intact. The original held()
        // slot may run before our observer, so detach it before the threshold.
        if (gesture == VoiceGesture::Idle && voice && buttons[Voice] &&
            zeroMode("GUI_messageDisplayState", "None") &&
            QObject::disconnect(buttons[Voice], SIGNAL(held()), voice, SLOT(voiceButtonHeld())))
            gesture = VoiceGesture::Pending;
    }

    void holdVoice() {
        if (gesture == VoiceGesture::Idle || !voice || !buttons[Voice]) return;
        // QtCar can reconnect the assistant after a message closes mid-press.
        // Remove that late slot before Qt delivers this same held() to it.
        QObject::disconnect(buttons[Voice], SIGNAL(held()), voice, SLOT(voiceButtonHeld()));
        if (gesture != VoiceGesture::Pending) return;
        gesture = VoiceGesture::Native;
        if (!zeroMode("GUI_messageDisplayState", "None")) return;
        if (zeroMode("GUI_steeringWheelControlsMode", "Normal") &&
            send(opaque, WheelAction::Voice, true)) {
            gesture = VoiceGesture::Siri;
        } else {
            // Reconnecting alone would miss the held() already in progress.
            QMetaObject::invokeMethod(voice, "voiceButtonHeld", Qt::DirectConnection);
        }
    }

    void releaseVoice(bool notify) {
        if (gesture == VoiceGesture::Idle) return;
        const bool siri = gesture == VoiceGesture::Siri;
        gesture = VoiceGesture::Idle;
        // ConversationManager owns the button while a message is displayed.
        if (voice && buttons[Voice] && zeroMode("GUI_messageDisplayState", "None"))
            QObject::connect(buttons[Voice], SIGNAL(held()), voice,
                             SLOT(voiceButtonHeld()), Qt::UniqueConnection);
        if (siri && notify) send(opaque, WheelAction::Voice, false);
    }

    void restoreVolume() {
        if (!promptSelected) return;
        promptSelected = false;
        // Re-evaluate current calls, native guidance and assistants. The
        // media target from before the prompt may no longer be appropriate.
        if (manager) QMetaObject::invokeMethod(manager, "updateVolumeSource", Qt::DirectConnection);
    }

    void restore(bool notify) {
        phoneButtons = false;
        phone = PhoneState::None;
        hold[Top] = hold[Bottom] = Hold::Ignore;
        restoreVolume();
        releaseVoice(notify);
        for (auto &button : buttons)
            if (button) QObject::disconnect(button, nullptr, this, nullptr);
        while (captured) {
            const auto &binding = media[--captured];
            if (buttons[binding.button] && manager)
                QObject::connect(buttons[binding.button], binding.event, manager,
                                 binding.nativeSlot, Qt::UniqueConnection);
        }
        for (auto &button : buttons) button = nullptr;
        manager = voice = nullptr;
    }

    bool phoneKey(Button button) const {
        return (button == Top && phone == PhoneState::Ringing) ||
               (button == Bottom && phone == PhoneState::Active);
    }

    void handle(int id) {
        if (id == VoiceRelease) { releaseVoice(true); return; }
        if (id == VoiceHeld) { holdVoice(); return; }
        if (id == TopPress || id == BottomPress) {
            const Button button = id == TopPress ? Top : Bottom;
            hold[button] = Hold::Ignore;
            if (!phoneButtons || !manager || !zeroMode("GUI_steeringWheelControlsMode", "Normal"))
                return;
            if (!phoneKey(button)) hold[button] = Hold::Media;
            else if (zeroMode("GUI_messageDisplayState", "None")) hold[button] = Hold::Phone;
            return;
        }
        if (id < mediaCount && media[id].button != Middle && phoneButtons) {
            const auto button = media[id].button;
            const Hold intent = hold[button];
            hold[button] = Hold::Ignore;
            if (media[id].onHold) {
                // Consume a hold once. Never retarget it when a phone rings
                // mid-press, and always leave native PhoneCall mode alone.
                if (intent == Hold::Ignore) return;
                if (intent == Hold::Phone) {
                    if (!phoneKey(button) || !manager ||
                        !zeroMode("GUI_steeringWheelControlsMode", "Normal") ||
                        !zeroMode("GUI_messageDisplayState", "None")) return;
                    const auto action = button == Top ? WheelAction::PhoneAccept : WheelAction::PhoneEnd;
                    if (send(opaque, action, true)) send(opaque, action, false);
                    return;
                }
                if (phoneKey(button)) return;
            }
        }
        if (!manager || !zeroMode("GUI_steeringWheelControlsMode", "Normal")) return;
        if (id == VoicePress) {
            pressVoice();
            return;
        }
        const auto action = media[id].action;
        if (action == WheelAction::PlayPause) {
            // mediaPlayPause() instead handles mute during a video call
            // (source 3), and ignores the key during a phone call (2).
            int source;
            std::memcpy(&source, reinterpret_cast<const unsigned char *>(manager.data())
                        + volumeSourceOffset, sizeof(source));
            if (source == 2 || source == 3) {
                QMetaObject::invokeMethod(manager, "mediaPlayPause", Qt::DirectConnection);
                return;
            }
            if (readQtCarValue("GUI_fartOnSteeringButton").toBool()) return;
        }
        // Never fall through to native music on a transient transport failure.
        if (send(opaque, action, true)) send(opaque, action, false);
    }

    int qt_metacall(QMetaObject::Call call, int id, void **args) override {
        id = QObject::qt_metacall(call, id, args);
        if (id < 0 || call != QMetaObject::InvokeMetaMethod) return id;
        if ((state == State::Ready || state == State::MediaOnly) && id < EventCount) handle(id);
        return id - EventCount;
    }

public:
    SteeringControls(QObject *parent, WheelSend callback, void *context)
        : QObject(parent), send(callback), opaque(context) {
        // Qt 4's QElapsedTimer has no initializing constructor.
        lastAttempt.invalidate();
    }
    ~SteeringControls() override { restore(false); }

    void setPhone(PhoneState next) {
        if (next == phone) return;
        phone = next;
        for (auto &intent : hold)
            if (intent == Hold::Phone) intent = Hold::Ignore;
    }

    void selectPrompt(bool playing) {
        if (!playing || !captured || !manager ||
            !zeroMode("GUI_steeringWheelControlsMode", "Normal")) {
            restoreVolume();
            return;
        }
        auto *target = reinterpret_cast<unsigned char *>(manager.data()) + targetOffset;
        VolumeTarget current;
        std::memcpy(&current, target, targetBytes);
        // QtCar can reselect its target at any time, e.g. on an incoming call.
        if (current.source != 1) promptSelected = false;
        if (current.source != 0 && !promptSelected) return;
        // Recheck while selected too: muting in Settings must take effect
        // before the next wheel turn, even on a continuous test stream.
        const auto muted = readQtCarValue("GUI_muteNavVolume");
        if (muted.type() != QVariant::Bool || muted.toBool() ||
            !(readQtCarValue("GUI_navAudioVolume").toDouble() > 0)) {
            restoreVolume();
            return;
        }
        if (promptSelected || current.level != &GUI_audioVolume ||
            current.mute != &GUI_muteAudioRequest || !std::isfinite(current.maximum) ||
            current.maximum < 1.0) return;
        const auto *meta = manager->metaObject();
        if (meta->indexOfMethod("updateVolumeSource()") < 0 ||
            meta->indexOfSignal("volumeControlModeChanged()") < 0) return;
        const VolumeTarget nav{&GUI_navAudioVolume, &GUI_muteNavVolume, 1.0, 1.0, current.maximum, 1};
        std::memcpy(target, &nav, targetBytes);
        promptSelected = true;
        QMetaObject::invokeMethod(manager, "volumeControlModeChanged", Qt::DirectConnection);
    }

    void setConnected(bool active) {
        if (!active) {
            if (state == State::Idle) return;
            restore(true);
            lastAttempt.invalidate();
            transition(State::Idle);
            return;
        }

        // QPointer also notices a QtCar service being recreated mid-session.
        if (captured && (!manager || !buttons[Top] || !buttons[Bottom] || !buttons[Middle])) {
            restore(true);
            transition(State::Waiting);
        }
        if (state == State::Ready) {
            if (voice && buttons[Voice]) return;
            releaseVoice(true);
            if (buttons[Voice]) QObject::disconnect(buttons[Voice], nullptr, this, nullptr);
            voice = nullptr;
            transition(State::MediaOnly);
        }

        // The GUI tick checks session ownership first. No independent timer
        // can reclaim the wheel after a disconnect or expired heartbeat.
        if (lastAttempt.isValid() && lastAttempt.elapsed() < 1000) return;
        lastAttempt.start();
        if (!captured && !captureMedia()) {
            restore(false);
            transition(State::Waiting);
            return;
        }
        transition(captureVoice() ? State::Ready : State::MediaOnly);
    }
};

} // namespace

QObject *installSteeringControls(QObject *parent, WheelSend send, void *opaque) {
    return parent && send ? new SteeringControls(parent, send, opaque) : nullptr;
}

void setSteeringConnected(QObject *controls, bool connected, bool promptPlaying, PhoneState phone) {
    if (!controls) return;
    auto *wheel = static_cast<SteeringControls *>(controls);
    wheel->setConnected(connected);
    if (connected) {
        wheel->setPhone(phone);
        wheel->selectPrompt(promptPlaying);
    }
}

} // namespace allplay
