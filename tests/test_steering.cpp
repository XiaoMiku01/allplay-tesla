// QtCore 4.8.7 fixture. Match only the sender layout and original Qt
// connections used by the native QtCar adapter. No vehicle services are loaded.
#include "steering_controls.h"
#include "qtcar_inputs.h"
#include "vehicle_link.h"
#include <QtCore/QCoreApplication>
#include <QtCore/QElapsedTimer>
#include <QtCore/QVariant>
#include <unistd.h>
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <new>
#include <utility>
#include <vector>

using namespace allplay;
using Edge = std::pair<WheelAction, bool>;
static std::vector<Edge> edges;
static QVariant mode(0), messages(0);
static bool specialButton, transport = true;
class RealDataValue { public: double value; };
class BoolDataValue { public: bool value; };
RealDataValue GUI_audioVolume{2.0}, GUI_navAudioVolume{4.0};
BoolDataValue GUI_muteAudioRequest{}, GUI_muteNavVolume{};

QVariant allplay::readQtCarValue(const char *name, const char **issue) {
    if (issue) *issue = nullptr;
    if (!std::strcmp(name, "GUI_steeringWheelControlsMode")) return mode;
    if (!std::strcmp(name, "GUI_messageDisplayState")) return messages;
    if (!std::strcmp(name, "GUI_muteNavVolume")) return GUI_muteNavVolume.value;
    if (!std::strcmp(name, "GUI_navAudioVolume")) return GUI_navAudioVolume.value;
    if (!std::strcmp(name, "GUI_fartOnSteeringButton")) return specialButton;
    if (!std::strcmp(name, "VAPI_rightHandDrive")) return true;
    if (!std::strcmp(name, "VAPI_vehicleSpeed")) return 0.0;
    if (!std::strcmp(name, "VAPI_shiftState")) return 1;
    if (!std::strcmp(name, "GUI_dayMode")) return true;
    assert(false);
    return QVariant();
}

static bool sendEdge(void *context, WheelAction action, bool down) {
    assert(context == &edges);
    if (!transport) return false;
    edges.emplace_back(action, down);
    return true;
}

static void expectClick(WheelAction action) {
    assert(edges.size() == 2 && edges[0] == Edge(action, true) &&
           edges[1] == Edge(action, false));
    edges.clear();
}

class SteeringWheelButtonListener : public QObject {
    Q_OBJECT
public:
    void click() { emit pressed(); emit released(); }
    void hold() { emit pressed(); emit held(); emit releasedAfterHold(); }
    void press() { emit pressed(); }
    void release() { emit released(); }
    void reachHold() { emit held(); }
    void releaseHold() { emit releasedAfterHold(); }
    void finishHold() { emit held(); emit releasedAfterHold(); }
signals:
    void pressed();
    void released();
    void held();
    void releasedAfterHold();
    void releasedAfterDoublePress();
};

class VoiceControlHandler : public QObject {
    Q_OBJECT
public:
    static QObject *instance();
    int taps = 0, holds = 0;
public slots:
    void voiceButtonPressed() { ++taps; }
    void voiceButtonHeld() { ++holds; }
};
static bool voiceReady = true;
static unsigned voiceLookups;
QObject *VoiceControlHandler::instance() {
    static VoiceControlHandler handler;
    ++voiceLookups;
    return voiceReady ? &handler : nullptr;
}

struct TestVolumeTarget {
    RealDataValue *level = &GUI_audioVolume;
    BoolDataValue *muted = &GUI_muteAudioRequest;
    double step = 0.5, minimum = 0, maximum = 11;
    int source = 0, reserved = 12345;
};
static_assert(ALLPLAY_VOLUME_TARGET_OFFSET + offsetof(TestVolumeTarget, source) ==
              ALLPLAY_VOLUME_SOURCE_OFFSET);

// The embedded senders need not be equally spaced or in declaration order.
using Listener = SteeringWheelButtonListener;
constexpr size_t buttonOffsets[] = {
    ALLPLAY_BUTTON_TOP_OFFSET, ALLPLAY_BUTTON_BOTTOM_OFFSET,
    ALLPLAY_BUTTON_MIDDLE_OFFSET, ALLPLAY_BUTTON_VOICE_OFFSET
};
constexpr size_t managerLayoutSize() {
    constexpr size_t target = ALLPLAY_VOLUME_TARGET_OFFSET;
    constexpr size_t targetEnd = target + sizeof(TestVolumeTarget);
    static_assert(target >= sizeof(QObject) && target % alignof(TestVolumeTarget) == 0);
    size_t end = targetEnd;
    for (const auto &a : buttonOffsets) {
        if (a < sizeof(QObject) || a % alignof(Listener) != 0 ||
            (a < targetEnd && a + sizeof(Listener) > target)) return 0;
        for (const auto &b : buttonOffsets)
            if (&a != &b && a <= b && a + sizeof(Listener) > b) return 0;
        end = std::max(end, a + sizeof(Listener));
    }
    return end - sizeof(QObject);
}
static_assert(managerLayoutSize() > 0, "Invalid or overlapping QtCar button offsets");

class SteeringWheelControlsManager : public QObject {
    Q_OBJECT
    alignas(TestVolumeTarget) alignas(Listener) unsigned char layout[managerLayoutSize()];
    template<class T> T &place(size_t offset) {
        assert(layout == reinterpret_cast<unsigned char *>(this) + sizeof(QObject));
        return *new (layout + (offset - sizeof(QObject))) T{};
    }
public:
    TestVolumeTarget &volume = place<TestVolumeTarget>(ALLPLAY_VOLUME_TARGET_OFFSET);
    Listener &prev = place<Listener>(buttonOffsets[0]);
    Listener &next = place<Listener>(buttonOffsets[1]);
    Listener &middle = place<Listener>(buttonOffsets[2]);
    Listener &voice = place<Listener>(buttonOffsets[3]);
    Listener other;
    int native = 0, observers = 0, mute = 0, message = 0, changes = 0;
    static QObject *instance();
    SteeringWheelControlsManager() {
        assert(connect(&prev, SIGNAL(released()), this, SLOT(mediaTrackPrev())));
        assert(connect(&prev, SIGNAL(held()), this, SLOT(mediaFavoritePrev())));
        assert(connect(&next, SIGNAL(released()), this, SLOT(mediaTrackNext())));
        assert(connect(&next, SIGNAL(held()), this, SLOT(mediaFavoriteNext())));
        assert(connect(&middle, SIGNAL(released()), this, SLOT(mediaPlayPause())));
        assert(connect(&next, SIGNAL(released()), this, SLOT(nonMedia())));
        assert(connect(&other, SIGNAL(released()), this, SLOT(nonMedia())));
        assert(connect(&middle, SIGNAL(held()), this, SLOT(nonMedia())));
        assert(connect(this, SIGNAL(volumeControlModeChanged()), this, SLOT(modeChanged())));
        setConversation(false);
    }
    ~SteeringWheelControlsManager() override {
        voice.~Listener();
        middle.~Listener();
        next.~Listener();
        prev.~Listener();
        volume.~TestVolumeTarget();
    }
    void setConversation(bool active) {
        auto *handler = VoiceControlHandler::instance();
        messages = active ? 1 : 0;
        if (active) {
            disconnect(&voice, nullptr, handler, nullptr);
            assert(connect(&voice, SIGNAL(released()), this, SLOT(conversation())));
        } else {
            disconnect(&voice, SIGNAL(released()), this, SLOT(conversation()));
            assert(connect(&voice, SIGNAL(released()), handler, SLOT(voiceButtonPressed())));
            assert(connect(&voice, SIGNAL(held()), handler, SLOT(voiceButtonHeld())));
        }
    }
signals:
    void volumeControlModeChanged();
public slots:
    void modeChanged() { ++changes; }
    void updateVolumeSource() {
        if (volume.source != 1) return;
        volume.level = &GUI_audioVolume;
        volume.muted = &GUI_muteAudioRequest;
        volume.step = 0.5;
        volume.minimum = volume.source = 0;
        emit volumeControlModeChanged();
    }
    void mediaTrackPrev() { ++native; }
    void mediaTrackNext() { ++native; }
    void mediaFavoritePrev() { ++native; }
    void mediaFavoriteNext() { ++native; }
    void mediaPlayPause() {
        if (volume.source == 3) ++mute;
        else if (volume.source != 2) ++native;
    }
    void nonMedia() { ++observers; }
    void conversation() { ++message; }
};
static SteeringWheelControlsManager *replacement;
static unsigned managerLookups;
QObject *SteeringWheelControlsManager::instance() {
    static SteeringWheelControlsManager manager;
    ++managerLookups;
    return replacement ? replacement : &manager;
}

static void checkRecovery(SteeringWheelControlsManager &m, VoiceControlHandler &v) {
    QObject owner;
    QObject *controls = installSteeringControls(&owner, sendEdge, &edges);
    const int native = m.native, taps = v.taps, holds = v.holds;
    const unsigned initial = managerLookups;
    assert(QObject::disconnect(&m.middle, SIGNAL(released()), &m, SLOT(mediaPlayPause())));
    setSteeringConnected(controls, true);
    assert(QObject::connect(&m.middle, SIGNAL(released()), &m, SLOT(mediaPlayPause())));
    for (int i = 0; i < 20; ++i) setSteeringConnected(controls, true);
    assert(managerLookups == initial + 1);
    m.next.click(); m.next.hold(); m.prev.click(); m.prev.hold(); m.middle.click();
    assert(m.native == native + 5 && edges.empty());

    // The manager is now ready, but its separate voice handler is still late.
    voiceReady = false;
    usleep(1050000);
    setSteeringConnected(controls, true);
    m.next.click(); expectClick(WheelAction::Next);
    m.voice.click();
    assert(v.taps == taps + 1 && edges.empty());
    voiceReady = true;
    const unsigned attempts = voiceLookups;
    for (int i = 0; i < 20; ++i) setSteeringConnected(controls, true);
    assert(voiceLookups == attempts);
    usleep(1050000);
    setSteeringConnected(controls, true);
    m.voice.click();
    assert(v.taps == taps + 2 && edges.empty());
    m.voice.hold(); expectClick(WheelAction::Voice);
    m.middle.click(); expectClick(WheelAction::PlayPause);
    assert(managerLookups == initial + 2 && voiceLookups == attempts + 1);
    assert(m.native == native + 5 && v.holds == holds);
    setSteeringConnected(controls, false);
    m.next.click(); m.voice.click();
    assert(m.native == native + 6 && v.taps == taps + 3 && edges.empty());

    // Destruction also destroys all embedded senders. Close the in-flight
    // gesture once, without installing native slots on a replacement object.
    replacement = new SteeringWheelControlsManager;
    setSteeringConnected(controls, true);
    replacement->voice.press();
    assert(edges.empty());
    replacement->voice.reachHold();
    delete replacement;
    replacement = nullptr;
    setSteeringConnected(controls, true);
    expectClick(WheelAction::Voice);
    setSteeringConnected(controls, false);
    m.prev.click(); m.voice.click();
    assert(m.native == native + 7 && v.taps == taps + 4 && v.holds == holds && edges.empty());
}

static void checkVoice(QObject *controls, SteeringWheelControlsManager &m, VoiceControlHandler &v) {
    const int taps = v.taps, holds = v.holds;
    m.voice.press();
    assert(edges.empty() && v.taps == taps);
    m.voice.release();
    assert(edges.empty() && v.taps == taps + 1);

    // No request at press. Start Siri once at QtCar's hold threshold.
    m.voice.press();
    assert(edges.empty());
    m.voice.reachHold();
    m.voice.reachHold();
    assert(edges.size() == 1 && edges[0] == Edge(WheelAction::Voice, true));
    m.voice.releaseHold();
    expectClick(WheelAction::Voice);
    assert(v.taps == taps + 1 && v.holds == holds);

    transport = false;
    m.voice.click();
    m.voice.hold();
    transport = true;
    assert(v.taps == taps + 2 && v.holds == holds + 1 && edges.empty());
    m.voice.press();
    mode = 1;
    m.voice.finishHold();
    mode = 0;
    assert(v.holds == holds + 2 && edges.empty());

    m.setConversation(true);
    m.voice.click();
    m.voice.hold();
    assert(m.message == 1 && edges.empty());
    m.setConversation(false);
    m.voice.press();
    m.setConversation(true);
    m.voice.release();
    assert(m.message == 2 && v.taps == taps + 2 && edges.empty());
    m.setConversation(false);
    m.voice.press();
    m.setConversation(true);
    m.voice.finishHold();
    assert(v.holds == holds + 2 && edges.empty());
    m.setConversation(false);

    // A conversation can reattach the native slots during a press.
    m.voice.press();
    m.setConversation(true);
    m.setConversation(false);
    m.voice.release();
    assert(v.taps == taps + 3 && edges.empty());
    m.voice.press();
    m.setConversation(true);
    m.setConversation(false);
    m.voice.finishHold();
    expectClick(WheelAction::Voice);
    assert(v.holds == holds + 2);

    // Release Siri even if the message handler now owns the button.
    m.voice.press();
    m.voice.reachHold();
    m.setConversation(true);
    m.voice.releaseHold();
    expectClick(WheelAction::Voice);
    m.setConversation(false);

    m.voice.press();
    setSteeringConnected(controls, false);
    m.voice.release();
    assert(v.taps == taps + 4 && edges.empty());
    setSteeringConnected(controls, true);
    m.voice.press();
    m.voice.reachHold();
    setSteeringConnected(controls, false);
    expectClick(WheelAction::Voice);
    m.voice.releaseHold();
    m.voice.hold();
    assert(v.taps == taps + 4 && v.holds == holds + 3 && edges.empty());
}

static void checkPhone(QObject *controls, SteeringWheelControlsManager &m) {
    PhoneTracker calls;
    const auto update = [&](uint8_t status, uint8_t direction, uint8_t call) {
        return calls.update({0, 5, 0, 2, status, 0, 5, 0, 3, direction, 0, 6, 0, 4, call, 0});
    };
    assert(update(2, 2, 'a') == PhoneState::None);
    assert(update(2, 1, 'a') == PhoneState::Ringing);
    assert(update(4, 1, 'a') == PhoneState::Active);
    assert(update(2, 1, 'b') == PhoneState::None);
    assert(update(0, 1, 'b') == PhoneState::Active);
    assert(update(6, 1, 'a') == PhoneState::None);
    assert(calls.update({0, 5, 0, 2, 4}) == PhoneState::None);
    assert(calls.update({0, 5, 0, 2}) == PhoneState::None);

    auto state = [&](PhoneState s) { setSteeringConnected(controls, true, false, s); };
    state(PhoneState::None);
    m.prev.press();
    state(PhoneState::Ringing);
    m.prev.finishHold();
    assert(edges.empty());
    m.prev.click(); expectClick(WheelAction::Previous);
    m.prev.press(); m.prev.reachHold(); m.prev.reachHold(); m.prev.releaseHold();
    expectClick(WheelAction::PhoneAccept);
    m.prev.press();
    state(PhoneState::Active);
    m.prev.finishHold();
    assert(edges.empty());
    m.next.click(); expectClick(WheelAction::Next);
    m.next.hold(); expectClick(WheelAction::PhoneEnd);
    mode = "PhoneCall";
    m.next.hold();
    mode = "Normal";
    messages = 1;
    m.next.hold();
    messages = 0;
    assert(edges.empty());
    m.next.press();
    state(PhoneState::None);
    state(PhoneState::Active);
    m.next.finishHold();
    assert(edges.empty());
    setSteeringConnected(controls, false);
}

// Drive the actual GUI timer and socket, including a break in the event
// channel while the same projection is still displayed.
static void checkBridge(SteeringWheelControlsManager &m, VoiceControlHandler &v) {
    QObject view;
    const auto &host = installQtCarInputs(&view);
    VehicleLink receiver;
    VehicleMessage message;
    auto readEvent = [&] {
        QElapsedTimer timer;
        timer.start();
        while (!receiver.receive(message)) {
            if (timer.elapsed() >= 500) return false;
            usleep(3000);
        }
        return true;
    };
    auto sync = [&](uint64_t generation, bool projecting, bool prompt = false) {
        receiver.request(generation, false, projecting, 0, prompt);
        QElapsedTimer timer;
        timer.start();
        while (!receiver.receive(message)) {
            assert(timer.elapsed() < 2500);
            receiver.request(generation, false, projecting, 0, prompt);
            QCoreApplication::processEvents();
            usleep(5000);
        }
        assert(message.kind == VehicleMessage::State);
        assert(host.session() == generation);
        assert(message.state.rightHandDrive == 1 && message.state.night == 0 && !message.state.fix.valid);
    };
    const int before = m.native;
    sync(0, false);
    m.prev.click();
    assert(m.native == before + 1);
    sync(1, true);
    m.next.click();
    assert(readEvent() && message.action == WheelAction::Next && message.down);
    assert(readEvent() && !message.down && m.native == before + 1);
    sync(1, true, true);
    sync(1, true, true);
    auto &volume = m.volume;
    assert(m.changes == 1 && volume.source == 1 && volume.level == &GUI_navAudioVolume);
    assert(volume.step == 1 && volume.minimum == 1 && volume.maximum == 11 && volume.reserved == 12345);
    assert(volume.muted == &GUI_muteNavVolume && GUI_audioVolume.value == 2 && GUI_navAudioVolume.value == 4);
    GUI_muteNavVolume.value = true;
    sync(1, true, true);
    assert(!volume.source && volume.level == &GUI_audioVolume && GUI_muteNavVolume.value);
    GUI_muteNavVolume.value = false;
    for (int priority : {2, 3, 4, 5}) {
        volume.source = priority;
        sync(1, true, true);
        assert(volume.source == priority);
    }
    volume.source = 0;
    sync(1, true, true);
    assert(volume.source == 1);
    sync(1, true);
    assert(!volume.source && volume.level == &GUI_audioVolume && volume.step == 0.5);
    const int taps = v.taps, holds = v.holds;
    m.voice.click();
    m.voice.press();
    assert(v.taps == taps + 1 && !receiver.receive(message));
    m.voice.reachHold();
    assert(readEvent() && message.action == WheelAction::Voice && message.down);
    m.voice.releaseHold();
    assert(readEvent() && message.action == WheelAction::Voice && !message.down);
    assert(v.holds == holds && v.taps == taps + 1);
    sync(1, true, true);
    assert(volume.source == 1);
    sync(0, true);
    assert(host.ownsMedia() && !host.session());
    assert(!volume.source);
    m.voice.hold();
    assert(v.holds == holds + 1);
    m.prev.hold();
    assert(m.native == before + 1 && !receiver.receive(message));
    sync(2, true);
    m.prev.hold();
    assert(readEvent() && message.action == WheelAction::Previous && message.down);
    assert(readEvent() && !message.down && m.native == before + 1);
    sync(0, false);
    m.middle.click();
    assert(m.native == before + 2 && !receiver.receive(message));
    sync(3, true, true);
    assert(volume.source == 1);
    usleep(800000);
    QCoreApplication::processEvents();
    assert(!host.session() && !host.ownsMedia());
    assert(!volume.source && volume.level == &GUI_audioVolume);
    m.next.click();
    assert(m.native == before + 3);
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    auto &m = *static_cast<SteeringWheelControlsManager *>(SteeringWheelControlsManager::instance());
    auto &v = *static_cast<VoiceControlHandler *>(VoiceControlHandler::instance());
    QObject *controls = installSteeringControls(&app, sendEdge, &edges);
    m.prev.click();
    assert(m.native == 1 && edges.empty());
    for (int i = 0; i < 3; ++i) {
        setSteeringConnected(controls, true);
        setSteeringConnected(controls, true);
        m.next.click(); expectClick(WheelAction::Next);
        m.prev.click(); expectClick(WheelAction::Previous);
        m.prev.hold(); expectClick(WheelAction::Previous);
        m.next.hold(); expectClick(WheelAction::Next);
        m.middle.click(); expectClick(WheelAction::PlayPause);
        m.middle.hold();
        m.other.click();
        assert(m.native == 1 + i * 5 && m.observers == 3 + i * 4 && edges.empty());
        m.voice.click();
        assert(v.taps == 2*i + 1 && edges.empty());
        m.voice.hold(); expectClick(WheelAction::Voice);
        assert(v.taps == 2*i + 1 && v.holds == 0);
        setSteeringConnected(controls, false);
        setSteeringConnected(controls, false);
        m.next.click(); m.prev.click(); m.next.hold(); m.prev.hold(); m.middle.click();
        m.voice.click();
        assert(m.native == 6 + i * 5 && v.taps == 2*i + 2 && edges.empty());
    }
    setSteeringConnected(controls, true);
    mode = 1;
    m.next.click(); m.prev.hold(); m.middle.click();
    mode = QVariant();
    m.next.click();
    assert(m.native == 16 && edges.empty());
    mode = "Normal";
    m.prev.click(); expectClick(WheelAction::Previous);
    m.volume.source = 2; m.middle.click();
    m.volume.source = 3; m.middle.click();
    m.volume.source = 0;
    specialButton = true; m.middle.click(); specialButton = false;
    assert(m.native == 16 && m.mute == 1 && edges.empty());
    transport = false;
    m.next.click();
    assert(m.native == 16 && edges.empty());
    transport = true;
    checkVoice(controls, m, v);
    checkPhone(controls, m);

    // A missing fifth native connection must roll back all four changes.
    assert(QObject::disconnect(&m.middle, SIGNAL(released()), &m, SLOT(mediaPlayPause())));
    setSteeringConnected(controls, true);
    m.next.click(); m.prev.hold(); m.middle.click();
    assert(m.native == 18 && edges.empty());
    setSteeringConnected(controls, false);
    assert(QObject::connect(&m.middle, SIGNAL(released()), &m, SLOT(mediaPlayPause())));
    setSteeringConnected(controls, true);
    m.next.click(); expectClick(WheelAction::Next);
    delete controls;
    m.next.click(); m.middle.click();
    assert(m.native == 20 && edges.empty());
    checkRecovery(m, v);
    checkBridge(m, v);
    std::puts("PASS QtCar steering routing, tap=QtCar hold=Siri, messages, fallback and restoration");
}

#include "test_steering.moc"
