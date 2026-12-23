// Feed an already-connected RFCOMM/RFCOMM-like socket fd (received from BlueZ
// Profile1.NewConnection) into AllPlay's iAP2 WirelessTrigger state machine.
//
// usage: iap2-fd-test <fd> <btmac> <ip> <airplay-port> <ssid> <pass> <identity-dir> [name] [device-id] [pk-hex]
#include "iap2/wireless_client.h"
#include "mfi/mfi_identity.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>

class FdStream : public core::IByteStream {
public:
    explicit FdStream(int fd) : fd_(fd) {}
    ~FdStream() override { if (fd_ >= 0) ::close(fd_); }
    int read(uint8_t* buf, size_t n, int timeoutMs) override {
        struct pollfd p = { fd_, POLLIN, 0 };
        int r = ::poll(&p, 1, timeoutMs);
        if (r == 0) return 0;
        if (r < 0) return errno == EINTR ? 0 : -1;
        ssize_t nr = ::read(fd_, buf, n);
        if (nr < 0) return (errno == EINTR || errno == EAGAIN) ? 0 : -1;
        if (nr == 0) return -1;
        return (int)nr;
    }
    bool writeAll(const uint8_t* buf, size_t n) override {
        while (n) {
            ssize_t w = ::write(fd_, buf, n);
            if (w < 0) { if (errno == EINTR) continue; return false; }
            if (w == 0) return false;
            buf += w; n -= (size_t)w;
        }
        return true;
    }
    void close() override { if (fd_ >= 0) { ::close(fd_); fd_ = -1; } }
private:
    int fd_;
};

int main(int argc, char** argv) {
    if (argc < 8) {
        std::fprintf(stderr,
            "usage: %s <fd> <btmac> <ip> <port> <ssid> <pass> <identity-dir> [name] [device-id] [pk-hex]\n", argv[0]);
        return 2;
    }
    int fd = std::atoi(argv[1]);
    core::iap2::WirelessTriggerConfig c;
    c.btMac = argv[2];
    c.ipAddresses = { argv[3] };
    c.airPlayPort = (uint16_t)std::atoi(argv[4]);
    c.ssid = argv[5];
    c.passphrase = argv[6];
    c.securityType = 2;
    if (std::strcmp(argv[7], "-") != 0) c.mfiDir = argv[7];
    if (argc > 8) c.name = argv[8];
    if (argc > 9) c.serial = c.deviceIdentifier = argv[9];
    if (argc > 10) c.publicKeyHex = argv[10];
    // We do not share memory with airplay-rx-test; always return false so the
    // trigger performs its 3s retry (resend 0x5703 + 0x4301, twice).
    c.phoneConnected = []() { return false; };

    std::fprintf(stderr, "iap2-fd-test: fd=%d port=%u\n", fd, c.airPlayPort);
    FdStream stream(fd);
    core::iap2::WirelessTrigger trigger(&stream, c);
    trigger.setProgress([](const std::string& s) { std::fprintf(stderr, "progress: %s\n", s.c_str()); });
    trigger.setStageCb([](core::iap2::TriggerStage st) {
        std::fprintf(stderr, "stage: %d\n", (int)st);
    });
    const bool ok = trigger.run();
    std::fprintf(stderr, "iap2-fd-test: run() -> %s err=%s\n", ok ? "true" : "false", trigger.error().c_str());
    return ok ? 0 : 1;
}
