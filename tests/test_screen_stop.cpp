// Simulate a peer that keeps its video stream open until TEARDOWN completes.
#include "airplay/video_stream.h"
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace {
using namespace std::chrono_literals;
enum class Scenario { Reading, Accepting, LateAccept };

struct State {
    std::mutex mu;
    std::condition_variable cv;
    bool waiting = false;
    unsigned stops = 0, reads = 0, interrupts = 0, destroyed = 0;
};

struct Stream final : core::ITcpStream {
    State& s;
    explicit Stream(State& state) : s(state) {}
    ~Stream() override { ++s.destroyed; }
    int read(uint8_t*, size_t, int) override {
        std::unique_lock<std::mutex> lock(s.mu);
        ++s.reads;
        s.waiting = true;
        s.cv.notify_all();
        assert(s.cv.wait_for(lock, 5s, [&] { return s.interrupts != 0; }));
        return -1;
    }
    void interruptIo() override {
        std::lock_guard<std::mutex> lock(s.mu);
        ++s.interrupts;
        s.cv.notify_all();
    }
    bool writeAll(const uint8_t*, size_t) override { return false; }
    void close() override {}
};

struct Listener final : core::ITcpListener {
    State& s;
    Scenario scenario;
    Listener(State& state, Scenario mode) : s(state), scenario(mode) {}
    bool start(const std::string&, uint16_t, std::string*) override { return true; }
    uint16_t port() const override { return 0; }
    std::unique_ptr<core::ITcpStream> accept(int) override {
        if (scenario == Scenario::Reading) return std::make_unique<Stream>(s);
        std::unique_lock<std::mutex> lock(s.mu);
        s.waiting = true;
        s.cv.notify_all();
        assert(s.cv.wait_for(lock, 5s, [&] { return s.stops != 0; }));
        // A connection can finish while the listener is being stopped.
        if (scenario == Scenario::LateAccept) return std::make_unique<Stream>(s);
        return {};
    }
    void stop() override {
        std::lock_guard<std::mutex> lock(s.mu);
        ++s.stops;
        s.cv.notify_all();
    }
};

void exercise(Scenario scenario) {
    State s;
    {
        core::airplay::ScreenStream screen(std::make_unique<Listener>(s, scenario),
            std::vector<uint8_t>(32), "1", 1920, 1080, nullptr);
        {
            std::unique_lock<std::mutex> lock(s.mu);
            assert(s.cv.wait_for(lock, 5s, [&] { return s.waiting; }));
        }
        screen.stop();
        screen.stop();
    }
    assert(s.stops == 1);
    assert(s.destroyed == unsigned(scenario != Scenario::Accepting));
    assert(s.reads == unsigned(scenario == Scenario::Reading));
    assert(s.interrupts == s.reads);
}
} // namespace

int main() {
    exercise(Scenario::Accepting);
    exercise(Scenario::LateAccept);
    exercise(Scenario::Reading);
}
