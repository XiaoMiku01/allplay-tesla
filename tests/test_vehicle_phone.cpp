// Two loopback sessions through the native receiver and the QtCar input bus.
// Run in the isolated runtime container, with synthetic vehicle state only.
#include "vehicle_inputs.h"
#include "posix/posix.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace allplay::posix {
std::unique_ptr<core::IMdnsAdvertiser> makeMdnsAdvertiser() { return {}; }
}

namespace {
using namespace allplay;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using core::airplay::Receiver;

#define CHECK(test) do { if (!(test)) { \
    std::fprintf(stderr, "vehicle phone test failed at line %d: %s\n", __LINE__, #test); \
    return false; } } while (0)

struct Discard final : core::IVideoOutput {
    void configure(core::VideoCodec, int, int, const std::vector<uint8_t>&) override {}
    bool feedAnnexB(const uint8_t*, size_t) override { return true; }
    void reset() override {}
    void flush() override {}
};

bool sendEvents(VehicleLink& host, VehicleState& state) {
    auto tap = [&](WheelAction action) { return host.key(action, true) && host.key(action, false); };
    // Duplicate samples and repeated key-down must yield only one phone event.
    CHECK(host.publish(state) && host.publish(state));
    CHECK(host.key(WheelAction::Next, true) && tap(WheelAction::Next));
    CHECK(tap(WheelAction::Previous));
    state.night = 0;
    CHECK(host.publish(state) && host.publish(state));
    CHECK(tap(WheelAction::PlayPause) && tap(WheelAction::Voice));
    return true;
}

bool exercise(const char* dir, char* phone, char* video) {
    VehicleLink host;
    host.pollHost(); // Start the view before its receiver.
    VehicleState state;
    state.rightHandDrive = 1;
    state.night = 1;
    Discard output;
    VehicleInputs inputs;
    core::airplay::ReceiverConfig cfg;
    cfg.ifname = "lo";
    cfg.bindAddr = "::ffff:127.0.0.1";
    cfg.port = 0;
    cfg.stateDir = cfg.mfiDir = dir;
    cfg.enableAvahi = false;
    cfg.video = &output;
    inputs.configure(cfg);
    Receiver rx;
    auto ready = Clock::now()+3s;
    while (!cfg.readRightHandDrive() && Clock::now()<ready) {
        inputs.poll(rx);
        if (host.pollHost()) CHECK(host.publish(state));
        std::this_thread::sleep_for(5ms);
    }
    CHECK(cfg.readRightHandDrive() && !host.key(WheelAction::Next, true));
    std::string error;
    if (!rx.start(cfg, allplay::posix::makePlatformServices(), &error)) {
        std::fprintf(stderr, "vehicle phone startup failed: %s\n", error.c_str());
        return false;
    }

    std::vector<std::string> args{phone, "--host", "127.0.0.1", "--port", std::to_string(rx.port()),
        "--h264", video, "--frames", "1", "--hold-ms", "0", "--test-vehicle"};
    std::vector<char*> command;
    for (auto& arg : args) command.push_back(arg.data());
    command.push_back(nullptr);
    uint64_t previous = 0;
    for (int round = 0; round < 2; ++round) {
        state.night = 1;
        pid_t pid;
        CHECK(posix_spawn(&pid, phone, nullptr, nullptr, command.data(), environ) == 0);
        const auto deadline = Clock::now() + 7s;
        bool sent = false, valid = true;
        int status = 0;
        for (;;) {
            inputs.poll(rx);
            if (host.pollHost()) {
                if (host.session() && !sent) {
                    sent = true;
                    valid &= host.session() != previous && !host.wantsLocation() && sendEvents(host, state);
                    previous = host.session();
                } else {
                    valid &= host.publish(state);
                }
            }
            const auto done = waitpid(pid, &status, WNOHANG);
            if (done == pid) break;
            if (done < 0 && errno != EINTR) return false;
            if (Clock::now() >= deadline) {
                kill(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                std::fprintf(stderr, "vehicle phone timed out\n");
                return false;
            }
            std::this_thread::sleep_for(5ms);
        }
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0 && sent && valid);
        while (rx.sessionActive() || host.session()) {
            CHECK(Clock::now() < deadline);
            inputs.poll(rx);
            if (host.pollHost()) CHECK(host.publish(state));
            std::this_thread::sleep_for(5ms);
        }
        CHECK(!rx.controlsReady() && !host.key(WheelAction::Previous, true));
    }
    std::puts("vehicle phone OK (right-hand drive, night/day, media, Siri, reconnect)");
    return true;
}
} // namespace

int main(int argc, char** argv) {
    char dir[] = "/tmp/allplay-vehicle-XXXXXX";
    if (argc != 3 || !mkdtemp(dir)) return 2;
    const bool ok = exercise(dir, argv[1], argv[2]);
    std::filesystem::remove_all(dir);
    return ok ? 0 : 1;
}
