#pragma once
#include "rootd_iap2.h"
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

namespace {
struct Fixture {
    char path[64] = "/tmp/allplay-iap2-test-XXXXXX";
    Fixture() {
        // Exercise the unmodified loader with a disposable local key and
        // inert certificate placeholder. Stop at identification, before auth.
        CHECK(mkdtemp(path));
        auto *key = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1");
        CHECK(key);
        auto *fp = std::fopen((std::string(path) + "/identity.pk8").c_str(), "wb");
        CHECK(fp && i2d_PrivateKey_fp(fp, key) == 1 && std::fclose(fp) == 0);
        EVP_PKEY_free(key);
        fp = std::fopen((std::string(path) + "/certificate.p7b").c_str(), "wb");
        CHECK(fp && std::fputs("test-only", fp) >= 0 && std::fclose(fp) == 0);
    }
    ~Fixture() {
        unlink((std::string(path) + "/identity.pk8").c_str());
        unlink((std::string(path) + "/certificate.p7b").c_str());
        rmdir(path);
    }
    void configure(const std::string &id = "fixture", bool absent = false,
                   const char *btMac = "02:00:00:00:00:01") const {
        const std::string key(64, '1');
        const std::string dir = std::string(path) + (absent ? "/missing" : "");
        RootdIap2Config cfg{btMac, "127.0.0.1", "lab", "test-only",
                            dir.c_str(), id.c_str(), key.c_str(), 7000};
        CHECK(rootd_iap2_configure(&cfg));
    }
};

} // namespace
