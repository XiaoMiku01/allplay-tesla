// Isolated receiver for fake_phone --test-mic. The only ALSA capture source
// in this process is a file of synthetic samples backed by the null plugin.
#include "airplay/server.h"
#include "microphone.h"
#include "posix/posix.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace allplay::posix {
std::unique_ptr<core::IMdnsAdvertiser> makeMdnsAdvertiser() { return {}; }
}

namespace {
struct Discard final : core::IVideoOutput, core::IAudioOutput {
    void configure(core::VideoCodec, int, int, const std::vector<uint8_t>&) override {}
    bool feedAnnexB(const uint8_t*, size_t) override { return true; }
    void configure(core::AudioCodec, int, int) override {}
    void feed(const uint8_t*, size_t, uint32_t) override {}
    void reset() override {}
    void flush() override {}
};

int exercise(const std::string& dir, char* phone, char* video) {
    const auto tone = dir + "/tone.raw";
    const auto config = dir + "/asound.conf";
    std::ofstream pcm(tone, std::ios::binary);
    for (int i = 0; i < 48000 * 2; ++i) {
        const int16_t sample = int16_t(4096 * std::sin(2 * M_PI * 440 * i / 48000));
        pcm.write(reinterpret_cast<const char*>(&sample), sizeof sample);
    }
    pcm.close();
    std::ofstream alsa(config);
    alsa << "pcm.plug { @args [ SLAVE ] @args.SLAVE { type string } "
            "type plug slave.pcm $SLAVE }\n"
            "pcm.null { type null }\n"
            "pcm.speechrec { type file slave.pcm null file \"/dev/null\" "
            "infile \"" << tone << "\" format raw }\n";
    alsa.close();
    if (!pcm || !alsa || setenv("ALSA_CONFIG_PATH", config.c_str(), 1)) return 1;

    Discard output;
    core::airplay::ReceiverConfig cfg;
    cfg.ifname = "lo";
    cfg.bindAddr = "::ffff:127.0.0.1";
    cfg.port = 0;
    cfg.stateDir = cfg.mfiDir = dir;
    cfg.enableAvahi = false;
    cfg.video = &output;
    cfg.audio = &output;
    cfg.makeInput = makeMicrophone;
    core::airplay::Receiver receiver;
    std::string error;
    if (!receiver.start(cfg, allplay::posix::makePlatformServices(), &error)) {
        std::fprintf(stderr, "Microphone test startup failed: %s\n", error.c_str());
        return 1;
    }
    std::vector<std::string> args{phone, "--host", "127.0.0.1", "--port",
        std::to_string(receiver.port()), "--h264", video, "--test-mic", "--no-touch", "--hold-ms", "0"};
    std::vector<char*> command;
    for (auto& arg : args) command.push_back(arg.data());
    command.push_back(nullptr);
    pid_t pid;
    if (posix_spawn(&pid, phone, nullptr, nullptr, command.data(), environ)) return 1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return 1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1;
}
} // namespace

int main(int argc, char** argv) {
    char dir[] = "/tmp/allplay-mic-XXXXXX";
    if (argc != 3 || !mkdtemp(dir)) return 2;
    const int result = exercise(dir, argv[1], argv[2]);
    std::filesystem::remove_all(dir);
    return result;
}
