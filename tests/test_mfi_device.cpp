// Exercise selection and the actual 3.0 transaction sequence without I2C,
// project credentials or a phone. Each test identity is disposable.
#include "mfi_device.h"

#include <openssl/pkcs7.h>
#include <openssl/x509.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <thread>
#include <unistd.h>

namespace {
using namespace allplay;
using Bytes = std::vector<uint8_t>;

struct Credentials {
    Bytes key, cert;
    std::unique_ptr<core::mfi::IMfiIdentity> signer;

    Credentials() {
        auto *pair = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1");
        X509 *x = X509_new();
        assert(pair && x && X509_set_pubkey(x, pair));
        assert(X509_gmtime_adj(X509_getm_notBefore(x), 0));
        assert(X509_gmtime_adj(X509_getm_notAfter(x), 3600));
        assert(X509_sign(x, pair, EVP_sha256()) > 0);
        PKCS7 *p7 = PKCS7_new();
        assert(p7 && PKCS7_set_type(p7, NID_pkcs7_signed));
        assert(PKCS7_content_new(p7, NID_pkcs7_data) && PKCS7_add_certificate(p7, x));
        unsigned char *data = nullptr;
        int size = i2d_PKCS7(p7, &data);
        assert(size > 128 && size <= 640);
        cert.assign(data, data + size);
        OPENSSL_free(data);
        data = nullptr;
        size = i2d_PrivateKey(pair, &data);
        assert(size > 0);
        key.assign(data, data + size);
        OPENSSL_free(data);
        PKCS7_free(p7);
        X509_free(x);
        EVP_PKEY_free(pair);
        signer = core::mfi::CertificateMfiIdentity::loadFromMemory(
            key.data(), key.size(), cert.data(), cert.size(), nullptr);
        assert(signer);
    }
};

struct Bus final : MfiBus {
    const Credentials& hardware;
    uint8_t reg = 0, version = 7, flags = 0xc0, status = 0x10;
    size_t advertised;
    Bytes challenge, response;
    bool pending = false, busy = false;
    int signatures = 0;

    explicit Bus(const Credentials& source) : hardware(source), advertised(source.cert.size()) {}

    bool write(const uint8_t *data, size_t length) override {
        // A register-select retry during a pending read would lose the page.
        assert(!pending);
        if (length == 1) {
            if (busy) { busy = false; errno = EIO; return false; }
            reg = data[0];
            pending = true;
            return true;
        }
        if (data[0] == 0x21) {
            assert(length == 33 && challenge.empty());
            challenge.assign(data + 1, data + length);
            return true;
        }
        assert(data[0] == 0x10 && length == 2 && data[1] == 1 && challenge.size() == 32);
        response = hardware.signer->signDigest(challenge.data(), challenge.size());
        challenge.clear();
        busy = true;
        ++signatures;
        return true;
    }

    bool read(uint8_t *data, size_t length) override {
        assert(pending);
        if (reg >= 0x30 && reg <= 0x35 && !busy) {
            busy = true;
            errno = EREMOTEIO;
            return false;
        }
        pending = false;
        busy = false;
        auto byte = [&](uint8_t value) { assert(length == 1); *data = value; };
        auto word = [&](size_t value) {
            assert(length == 2);
            data[0] = uint8_t(value >> 8);
            data[1] = uint8_t(value);
        };
        switch (reg) {
        case 0x00: byte(version); break;
        case 0x02: byte(3); break;
        case 0x05: byte(0); break;
        case 0x40: byte(flags); break;
        case 0x30: word(advertised); break;
        case 0x10: byte(status); break;
        case 0x11: word(response.size()); break;
        case 0x12:
            assert(length == 64 && response.size() == length);
            std::memcpy(data, response.data(), length);
            break;
        default: {
            assert(reg >= 0x31 && reg <= 0x35);
            const size_t offset = 128 * (reg - 0x31);
            assert(offset < hardware.cert.size());
            assert(length == std::min<size_t>(128, hardware.cert.size() - offset));
            std::memcpy(data, hardware.cert.data() + offset, length);
        }
        }
        return true;
    }
};

void save(const std::string& path, const Bytes& bytes) {
    FILE *file = std::fopen(path.c_str(), "wb");
    assert(file && std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size());
    assert(!std::fclose(file));
}
} // namespace

int main() {
    char dir[] = "/tmp/allplay-test-mfi-XXXXXX";
    assert(mkdtemp(dir));
    const std::string key = std::string(dir) + "/identity.pk8";
    const std::string cert = std::string(dir) + "/certificate.p7b";
    Credentials onboard, files;
    bool chip = true;
    assert(!selectMfiIdentity({}, dir, chip) && !chip);
    save(key, files.key);
    assert(!selectMfiIdentity({}, dir, chip) && !chip);
    save(cert, onboard.cert);
    assert(!selectMfiIdentity({}, dir, chip) && !chip); // mismatched key
    save(cert, files.cert);
    auto fallback = [&](std::unique_ptr<Bus> bus) {
        auto id = selectMfiIdentity(std::move(bus), dir, chip);
        assert(id && !chip && id->certificate() == files.cert);
    };
    fallback({});
    auto bus = [&] { return std::make_unique<Bus>(onboard); };
    auto old = bus();
    old->version = 5;
    fallback(std::move(old));
    auto empty = bus();
    empty->flags = 0x80;
    fallback(std::move(empty));
    auto oversized = bus();
    oversized->advertised = 641;
    fallback(std::move(oversized));
    auto bad = bus();
    bad->status = 0x80;
    fallback(std::move(bad));
    std::swap(onboard.signer, files.signer);
    fallback(bus()); // real signature, wrong key
    std::swap(onboard.signer, files.signer);

    auto device = bus();
    auto *probe = device.get();
    auto id = selectMfiIdentity(std::move(device), dir, chip);
    assert(id && chip && id->certificate() == onboard.cert && probe->signatures == 1);
    std::array<std::thread, 4> workers;
    for (auto& worker : workers) worker = std::thread([&] {
        uint8_t digest[32]{};
        bool ok = false;
        assert(id->signDigest(digest, sizeof digest, &ok).size() == 64 && ok);
    });
    for (auto& worker : workers) worker.join();
    assert(probe->signatures == 5);
    uint8_t bytes[32]{};
    bool ok = true;
    assert(id->signDigest(bytes, 31, &ok).empty() && !ok && probe->signatures == 5);
    probe->status = 0x80;
    assert(id->signDigest(bytes, 32, &ok).empty() && !ok);
    assert(id->certificate() == onboard.cert); // no mid-session fallback
    assert(!unlink(key.c_str()) && !unlink(cert.c_str()) && !rmdir(dir));
    assert(selectMfiIdentity(bus(), {}, chip) && chip);
}
