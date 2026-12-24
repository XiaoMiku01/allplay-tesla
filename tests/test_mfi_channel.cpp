// Real local credentials and packets, synthetic identity only.
#include "airplay/session.h"
#include "crypto/aes_ctr.h"
#include "crypto/hkdf.h"
#include "crypto/x25519.h"
#include "mfi_channel.h"
#include "rootd_control.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern "C" void rootd_iap2_receiver(int) {}
extern "C" void rootd_reconnect_ready(bool) {}

namespace {
using namespace allplay;
using namespace std::chrono_literals;
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
constexpr char self[] = "/proc/self/exe";

struct Fake final : core::mfi::IMfiIdentity {
    enum Reply { Normal, Reject, Oversized };
    std::atomic<Reply> reply{Normal};
    Bytes cert{1, 2, 3};
    mutable std::atomic<int> calls{0};
    const Bytes& certificate() const override { return cert; }
    Bytes signDigest(const uint8_t* digest, size_t n, bool* ok) const override {
        assert(digest && n == 32 && ok);
        ++calls;
        auto mode = reply.load();
        *ok = mode != Reject;
        std::this_thread::sleep_for(10ms);
        if (mode == Oversized) return Bytes(65);
        // Repeat the complete input so the mock phone can check both the
        // exact digest delivered to rootd and the response returned by it.
        Bytes result(digest, digest + n);
        result.insert(result.end(), digest, digest + n);
        return result;
    }
};

void checkSignature(const core::mfi::IMfiIdentity& id, uint8_t tag, bool expected) {
    uint8_t challenge[32];
    std::memset(challenge, tag, sizeof challenge);
    bool ok = !expected;
    auto response = id.signDigest(challenge, sizeof challenge, &ok);
    assert(ok == expected && response == (expected ? Bytes(64, tag) : Bytes{}));
}

void checkAuthSetup(const char* state, const core::mfi::IMfiIdentity& id, Fake& fake) {
    using namespace core::airplay;
    using namespace core::crypto;
    SessionConfig cfg;
    cfg.mfiDir.clear();
    cfg.stateDir = state;
    RtspRequest req;
    req.method = "POST";
    req.uri = "/auth-setup";
    auto phone = x25519Generate();
    req.body = {1};
    req.body.insert(req.body.end(), phone.pub.begin(), phone.pub.end());
    const int before = fake.calls;
    assert(Session(cfg).handle(req).status == 400 && fake.calls == before);

    cfg.mfiIdentity = &id;
    Session session(cfg);
    fake.reply = Fake::Reject;
    const auto denied = session.handle(req);
    assert(denied.status == 400 && denied.body.empty() && fake.calls == before + 1);
    fake.reply = Fake::Normal;
    const auto response = session.handle(req);
    assert(response.status == 200 && fake.calls == before + 2);
    assert(response.header("Content-Type") == "application/octet-stream");
    const auto& body = response.body;
    assert(body.size() == 32 + 4 + fake.cert.size() + 4 + 64);
    const Bytes fields{0, 0, 0, 3, 1, 2, 3, 0, 0, 0, 64};
    assert(std::equal(fields.begin(), fields.end(), body.begin() + 32));

    // The mock phone uses its own ephemeral key to check the encrypted
    // response against both public keys in this particular exchange.
    auto shared = x25519Shared(phone.priv.data(), body.data());
    assert(shared.size() == 32);
    auto derive = [&](const char* label) {
        Bytes input(label, label + std::strlen(label));
        input.insert(input.end(), shared.begin(), shared.end());
        return sha1(input);
    };
    const auto key = derive("AES-KEY"), iv = derive("AES-IV");
    auto plain = aes128Ctr(key.data(), iv.data(), body.data() + body.size() - 64, 64);
    Bytes keys(body.begin(), body.begin() + 32);
    keys.insert(keys.end(), phone.pub.begin(), phone.pub.end());
    auto digest = sha256(keys);
    assert(plain.size() == 64 && digest.size() == 32);
    assert(std::equal(digest.begin(), digest.end(), plain.begin()));
    assert(std::equal(digest.begin(), digest.end(), plain.begin() + 32));
}

// Exercise server-side checks without the client's length and peer checks.
void invalidRequest(const char* path, size_t size, bool passToChild = false) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(fd >= 0 && !connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr));
    uint8_t buf[33]{};
    assert(recv(fd, buf, sizeof buf, 0) == 3);
    if (passToChild) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) _exit(send(fd, buf, size, MSG_NOSIGNAL) == ssize_t(size) ? 0 : 1);
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    } else if (size) {
        assert(send(fd, buf, size, MSG_NOSIGNAL) == ssize_t(size));
    }
    pollfd r{fd, POLLIN, 0};
    assert(poll(&r, 1, 1500) == 1);
    // Linux may reset the connection when rejecting a pending packet.
    const auto n = recv(fd, buf, sizeof buf, 0);
    assert(n == 0 || (n < 0 && errno == ECONNRESET));
    close(fd);
}
} // namespace

int main() {
    alarm(15);
    char temp[] = "/tmp/allplay-mfi-XXXXXX";
    assert(mkdtemp(temp));
    const std::string name = std::string(temp) + "/socket";
    const char* path = name.c_str();
    int control[2];
    assert(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, control));
    const uid_t uid = geteuid(), other = uid ? 0 : 1;
    Fake fake;
    auto start = [&](uid_t user, const char* receiver) {
        assert(rootd_control_start(control[0], user, receiver, self, nullptr) >= 0);
        assert(startMfiChannel(getegid(), fake, path));
    };
    auto stop = [&] {
        stopMfiChannel();
        rootd_control_stop();
        assert(access(path, F_OK) != 0);
    };
    start(other, self);
    assert(!connectMfiChannel(path, uid));
    stop();
    start(uid, "/bin/sh"); // right UID, viewer executable only
    assert(!connectMfiChannel(path, uid));
    stop();

    auto began = Clock::now();
    assert(!connectMfiChannel(path, uid));
    assert(Clock::now() - began < 2s);
    std::thread delayed([&] {
        std::this_thread::sleep_for(100ms);
        start(uid, self);
    });
    auto id = connectMfiChannel(path, uid);
    delayed.join();
    assert(id && id->certificate() == fake.cert);
    assert(!connectMfiChannel(path, other));
    assert(!startMfiChannel(getegid(), fake, path));
    bool ok = true;
    uint8_t data[33]{};
    assert(id->signDigest(data, 31, &ok).empty() && !ok);
    assert(id->signDigest(data, 33).empty() && id->signDigest(nullptr, 32).empty());
    invalidRequest(path, 31);
    invalidRequest(path, 33);
    invalidRequest(path, 32, true);
    invalidRequest(path, 0); // idle client eventually disconnected
    assert(!fake.calls);
    fake.reply = Fake::Reject;
    checkSignature(*id, 0, false);
    fake.reply = Fake::Oversized;
    checkSignature(*id, 1, false);
    fake.reply = Fake::Normal;
    std::thread concurrent[4];
    for (int i = 0; i < 4; ++i)
        concurrent[i] = std::thread([&, i] { checkSignature(*id, i + 2, true); });
    for (auto& t : concurrent) t.join();
    assert(fake.calls == 6);
    stop();

    // A restarted daemon may serve the same identity, but never a different
    // identity under the certificate cached by the running receiver.
    start(uid, self);
    checkSignature(*id, 8, true);
    checkAuthSetup(temp, *id, fake);
    stop();
    fake.cert[0]++;
    start(uid, self);
    checkSignature(*id, 9, false);
    assert(fake.calls == 9);
    stop();
    stopMfiChannel();
    fake.cert.clear();
    assert(!startMfiChannel(getegid(), fake, path));
    fake.cert.resize(kMfiMaxCertificate + 1);
    assert(!startMfiChannel(getegid(), fake, path));
    close(control[0]);
    close(control[1]);
    assert(!rmdir(temp));
}
