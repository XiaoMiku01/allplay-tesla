#include "mfi_device.h"

#include <openssl/ecdsa.h>
#include <openssl/pkcs7.h>
#include <openssl/rand.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <linux/i2c-dev.h>
#include <mutex>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>

namespace allplay {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
using core::mfi::IMfiIdentity;

class VehicleBus final : public MfiBus {
    int fd_;
public:
    explicit VehicleBus(int fd) : fd_(fd) {}
    ~VehicleBus() override { close(fd_); }
    bool write(const uint8_t *data, size_t length) override {
        return ::write(fd_, data, length) == ssize_t(length);
    }
    bool read(uint8_t *data, size_t length) override {
        return ::read(fd_, data, length) == ssize_t(length);
    }
};

// Apple HomeKit ADK, HAPMFiHWAuth+Types.h (authentication coprocessor 3.0).
// Retry the failed phase only. Selecting the register again when the chip
// NACKs a pending read can keep it from ever returning the certificate.
class Chip final : public IMfiIdentity {
    std::unique_ptr<MfiBus> bus_;
    Bytes certificate_;
    mutable std::timed_mutex transaction_;

    template<class Operation>
    static bool retry(Clock::time_point deadline, Operation operation) {
        while (Clock::now() < deadline) {
            errno = 0;
            if (operation()) return true;
            if (errno != EINTR && errno != EIO && errno != EREMOTEIO &&
                errno != EAGAIN && errno != ENXIO && errno != ETIMEDOUT) break;
            std::this_thread::sleep_for(3ms);
        }
        return false;
    }

    bool send(const uint8_t *data, size_t length, Clock::time_point deadline) const {
        return retry(deadline, [&] { return bus_->write(data, length); });
    }

    bool get(uint8_t reg, uint8_t *data, size_t length, Clock::time_point deadline) const {
        return send(&reg, 1, deadline) &&
            retry(deadline, [&] { return bus_->read(data, length); });
    }

public:
    explicit Chip(std::unique_ptr<MfiBus> bus) : bus_(std::move(bus)) {}

    bool initialize() {
        const auto deadline = Clock::now() + 450ms;
        uint8_t value, length[2];
        if (!get(0x00, &value, 1, Clock::now() + 80ms) || value != 0x07 ||
            !get(0x02, &value, 1, deadline) || value != 3 ||
            !get(0x40, &value, 1, deadline) || (value & 0xc0) != 0xc0 ||
            !get(0x05, &value, 1, deadline) || // clear an earlier error
            !get(0x30, length, 2, deadline)) return false;
        const size_t size = (size_t(length[0]) << 8) | length[1];
        if (!size || size > 5 * 128) return false;
        certificate_.resize(size);
        for (size_t pos = 0; pos < size; pos += 128) {
            if (!get(uint8_t(0x31 + pos/128), certificate_.data() + pos,
                     std::min<size_t>(128, size - pos), deadline)) return false;
        }
        return get(0x05, &value, 1, deadline) && !value;
    }

    const Bytes& certificate() const override { return certificate_; }

    Bytes signDigest(const uint8_t *digest, size_t len, bool *ok) const override {
        if (ok) *ok = false;
        if (!digest || len != 32) return {};
        // Bluetooth workers and the receiver share one challenge/response buffer.
        std::unique_lock<std::timed_mutex> lock(transaction_, std::defer_lock);
        if (!lock.try_lock_for(2500ms)) return {};
        const auto deadline = Clock::now() + 1500ms;
        uint8_t value, length[2], challenge[33] = {0x21};
        std::memcpy(challenge + 1, digest, len);
        const uint8_t start[] = {0x10, 1};
        if (!get(0x05, &value, 1, deadline) ||
            !send(challenge, sizeof challenge, deadline) ||
            !send(start, sizeof start, deadline)) return {};

        // The chip can NACK even a register select while signing.
        do {
            std::this_thread::sleep_for(10ms);
            if (Clock::now() >= deadline || !get(0x10, &value, 1, deadline)) return {};
        } while (value == 0 || value == 1);
        Bytes signature(64);
        if (value != 0x10 || !get(0x11, length, 2, deadline) ||
            length[0] || length[1] != signature.size() ||
            !get(0x12, signature.data(), signature.size(), deadline) ||
            !get(0x05, &value, 1, deadline) || value) return {};
        if (ok) *ok = true;
        return signature;
    }
};

// Check possession and encoding locally. The phone still verifies the chain
// and decides whether to accept this accessory for CarPlay.
bool validIdentity(const IMfiIdentity& identity) {
    const auto& bytes = identity.certificate();
    if (bytes.empty() || bytes.size() > 16384) return false;
    const auto *p = bytes.data();
    std::unique_ptr<PKCS7, decltype(&PKCS7_free)> bundle(
        d2i_PKCS7(nullptr, &p, long(bytes.size())), PKCS7_free);
    if (!bundle || p != bytes.data() + bytes.size() || !PKCS7_type_is_signed(bundle.get()) ||
        !bundle->d.sign || !bundle->d.sign->cert) return false;
    X509 *cert = sk_X509_value(bundle->d.sign->cert, 0);
    EVP_PKEY *key = cert ? X509_get0_pubkey(cert) : nullptr;
    char group[64];
    if (!key || !EVP_PKEY_is_a(key, "EC") ||
        !EVP_PKEY_get_group_name(key, group, sizeof group, nullptr) ||
        OBJ_txt2nid(group) != NID_X9_62_prime256v1) return false;

    uint8_t digest[32];
    if (RAND_bytes(digest, sizeof digest) != 1) return false;
    bool ok = false;
    auto raw = identity.signDigest(digest, sizeof digest, &ok);
    if (!ok || raw.size() != 64) return false;
    std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)> sig(ECDSA_SIG_new(), ECDSA_SIG_free);
    if (!sig) return false;
    BIGNUM *r = BN_bin2bn(raw.data(), 32, nullptr), *s = BN_bin2bn(raw.data() + 32, 32, nullptr);
    if (!r || !s || !ECDSA_SIG_set0(sig.get(), r, s)) {
        BN_free(r);
        BN_free(s);
        return false;
    }
    uint8_t der[72], *out = der;
    const int size = i2d_ECDSA_SIG(sig.get(), &out);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new(key, nullptr), EVP_PKEY_CTX_free);
    return size > 0 && context && EVP_PKEY_verify_init(context.get()) > 0 &&
        EVP_PKEY_verify(context.get(), der, size_t(size), digest, sizeof digest) == 1;
}
} // namespace

std::unique_ptr<MfiBus> openVehicleMfiBus() {
    // Tesla's test-apple_mfi_detect.sh uses this exact address. Never scan
    // other buses, force access to a bound device, or change device modes.
    std::string vendor, adapter;
    std::getline(std::ifstream("/sys/class/dmi/id/sys_vendor"), vendor);
    std::getline(std::ifstream("/sys/bus/i2c/devices/i2c-2/name"), adapter);
    if (vendor != "Tesla" || adapter != "AMD MP2 i2c bus 0") return {};
    int fd = open("/dev/i2c-2", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return {};
    auto bus = std::make_unique<VehicleBus>(fd);
    if (flock(fd, LOCK_EX | LOCK_NB) || ioctl(fd, I2C_SLAVE, 0x10) < 0) return {};
    return bus;
}

std::unique_ptr<IMfiIdentity> selectMfiIdentity(
        std::unique_ptr<MfiBus> bus, const std::string& fallbackDir, bool& hardware) {
    hardware = false;
    if (bus) {
        auto chip = std::make_unique<Chip>(std::move(bus));
        if (chip->initialize() && validIdentity(*chip)) {
            hardware = true;
            return chip;
        }
    }
    if (fallbackDir.empty()) return {};
    auto files = core::mfi::CertificateMfiIdentity::load(fallbackDir, nullptr);
    if (!files || !validIdentity(*files)) return {};
    return files;
}
} // namespace allplay
