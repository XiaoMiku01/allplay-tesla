// Offline test of the media route protocol. No audio device or system daemon.
#include "media_route.h"
#include "audio_output.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
#define CHECK(test) do { if (!(test)) { \
    std::fprintf(stderr, "media route test failed at line %d: %s\n", __LINE__, #test); \
    std::exit(1); } } while (0)

void promptActivity(const char *dir) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Role = core::IAudioOutput::Role;
    PromptActivity activity;
    const auto start = Clock::now();
    CHECK(!activity.active(start));
    activity.written(start);
    CHECK(activity.active(start + 399ms) && !activity.active(start + 400ms));
    activity.written(start + 300ms);
    CHECK(activity.active(start + 600ms));
    activity.clear();

    // Isolated null PCMs only. Silent samples on the test page still count.
    const std::string path = std::string(dir) + "/asound.conf";
    auto *config = std::fopen(path.c_str(), "w");
    CHECK(config);
    std::fputs("pcm.music { type null }\npcm.guidance { type null }\n", config);
    CHECK(std::fclose(config) == 0 && setenv("ALSA_CONFIG_PATH", path.c_str(), 1) == 0);
    auto audio = makeAudioOutput("music", "guidance", false, &activity);
    auto main = audio->makeStream(Role::Main);
    auto prompt = audio->makeStream(Role::Alternate);
    auto write = [](core::IAudioOutput &stream) {
        const uint8_t data[960 * 2]{};
        stream.configure(core::AudioCodec::LPCM, 48000, 1);
        for (int i = 0; i < 4; ++i) stream.feed(data, sizeof data, i * 960);
    };
    write(*main);
    std::this_thread::sleep_for(100ms);
    CHECK(!activity.active());
    write(*prompt);
    auto deadline = Clock::now() + 2s;
    while (!activity.active() && Clock::now() < deadline) std::this_thread::sleep_for(2ms);
    CHECK(activity.active());
    main->reset();
    prompt->reset();
    CHECK(activity.active()); // gap while a new 101 stream is set up
    auto fallback = makeAudioOutput("music", "missing", false, &activity)->makeStream(Role::Alternate);
    write(*fallback);
    deadline = Clock::now() + 200ms;
    while (activity.active() && Clock::now() < deadline) std::this_thread::sleep_for(2ms);
    CHECK(!activity.active());
    fallback->reset();
    CHECK(unlink(path.c_str()) == 0);
    std::puts("OK: wheel focus follows navigation PCM writes, short gaps, expiry and media fallback");
}

struct Daemon {
    std::atomic<const char*> owner{nullptr};
    std::atomic<bool> truncate{false};
    std::atomic<int> dumps{0}, enables{0}, disables{0};

    std::string reply(const std::string& line) {
        if (line == "stream-dump\n") {
            ++dumps;
            std::string text = "\nstream list:\n\n";
            const char* who = owner.load();
            const std::string name = who ? "mediaserver" : "chromium-app";
            text += "stream: " + name + "\n\towner: " + (who ? who : "chromium") +
                    "\n\trole: ROLE_MUSIC\n\tenabled: 1\n\tpersist: 1\n\tpcm: " + name +
                    "\n\tsink: SINK_CABIN\n\tvolume: 1.000000\n\tsink_dev: SINK_DEV_MEDIA0\n\n";
            if (!truncate) text += "ok\n";
            return text;
        }
        if (line == "stream allplay enable mediaserver cabin\n") {
            CHECK(!owner.load() && !truncate);
            owner = "allplay";
            ++enables;
        } else {
            CHECK(line == "stream allplay disable mediaserver\n");
            CHECK(owner.load() && !std::strcmp(owner.load(), "allplay") && !truncate);
            owner = nullptr;
            ++disables;
        }
        return "ok\n";
    }

    void serve(int listener) {
        for (;;) {
            int fd = accept(listener, nullptr, nullptr);
            if (fd < 0) return;  // listener shutdown
            std::string line;
            char ch;
            while (recv(fd, &ch, 1, 0) == 1) {
                line += ch;
                CHECK(line.size() < 128);
                if (ch != '\n') continue;
                auto text = reply(line);
                CHECK(send(fd, text.data(), text.size(), MSG_NOSIGNAL) == ssize_t(text.size()));
                line.clear();
                if (truncate) break;  // EOF before the final acknowledgement
            }
            CHECK(line.empty());
            close(fd);
        }
    }
};
} // namespace

int main() {
    char dir[] = "/tmp/allplay-route-XXXXXX";
    CHECK(mkdtemp(dir));
    promptActivity(dir);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof addr.sun_path, "%s/audiod.sock", dir);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(listener >= 0 && bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    CHECK(listen(listener, 4) == 0);
    Daemon daemon;
    std::thread server([&] { daemon.serve(listener); });
    {
        MediaRoute route(addr.sun_path);
        CHECK(route.acquire() && route.acquire());
        route.release();
        CHECK(daemon.dumps == 1 && daemon.enables == 1 && daemon.disables == 0);
        route.release();
        CHECK(daemon.dumps == 2 && daemon.disables == 1);

        daemon.owner = "usb";
        route.recover();
        CHECK(route.acquire());
        route.release();
        CHECK(daemon.enables == 1 && daemon.disables == 1);

        daemon.owner = nullptr;
        CHECK(route.acquire());
        daemon.owner = "master-source-controller";
        route.release();
        CHECK(daemon.enables == 2 && daemon.disables == 1);

        daemon.owner = nullptr;
        daemon.truncate = true;
        CHECK(!route.acquire());
        daemon.owner = "allplay";
        route.recover();
        CHECK(daemon.enables == 2 && daemon.disables == 1);
        daemon.truncate = false;
        route.recover();
        CHECK(daemon.disables == 2 && !daemon.owner.load());
    }
    shutdown(listener, SHUT_RDWR);
    server.join();
    close(listener);
    CHECK(unlink(addr.sun_path) == 0 && rmdir(dir) == 0);
    std::puts("OK: shared audio route, owner changes, truncated dump and recovery");
}
