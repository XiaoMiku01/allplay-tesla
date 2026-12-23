#pragma once
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <array>
#include <cstring>
#include <memory>

namespace allplay {
// Even a directed message on the session bus can have monitors. Seal every
// View -> Receiver update, including keys and non-GPS snapshots, with the
// receiver's per-connection public key. The bus authenticates senders by
// unique name, UID and rootd-verified PID before this layer processes bytes.
// No private key leaves memory and there is no plaintext fallback.
class InputPrivacy {
    using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using Context = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    Key key{nullptr, EVP_PKEY_free};
    std::array<unsigned char, 384> publicKey{};
    int length = 0;
    static constexpr int bits = 2048;

    bool import(const unsigned char *data, size_t size) {
        if (!size || size > publicKey.size()) return false;
        if (key) return size_t(length) == size && !std::memcmp(data,publicKey.data(),size);
        const auto *ptr = data;
        Key received(d2i_PUBKEY(nullptr,&ptr,long(size)),EVP_PKEY_free);
        if (!received || ptr != data+size || EVP_PKEY_is_a(received.get(),"RSA") != 1 ||
            EVP_PKEY_get_bits(received.get()) != bits) return false;
        Context c(EVP_PKEY_CTX_new(received.get(),nullptr),EVP_PKEY_CTX_free);
        if (!c || EVP_PKEY_public_check(c.get()) != 1) return false;
        key = std::move(received);
        length = int(size);
        std::memcpy(publicKey.data(),data,size);
        return true;
    }

    template<class Packet> bool transform(bool encrypt, const Packet &src, Packet &dst) {
        if (!key || src.length <= 0 || size_t(src.length)>src.bytes.size()) return false;
        Context c(EVP_PKEY_CTX_new(key.get(),nullptr),EVP_PKEY_CTX_free);
        if (!c || (encrypt ? EVP_PKEY_encrypt_init : EVP_PKEY_decrypt_init)(c.get())<=0 ||
            EVP_PKEY_CTX_set_rsa_padding(c.get(),RSA_PKCS1_OAEP_PADDING)<=0 ||
            EVP_PKEY_CTX_set_rsa_oaep_md(c.get(),EVP_sha256())<=0 ||
            EVP_PKEY_CTX_set_rsa_mgf1_md(c.get(),EVP_sha256())<=0) return false;
        size_t size = dst.bytes.size();
        if ((encrypt ? EVP_PKEY_encrypt : EVP_PKEY_decrypt)(
                c.get(),dst.bytes.data(),&size,src.bytes.data(),src.length)<=0) return false;
        dst.length = int(size);
        return true;
    }
public:
    bool begin(bool gui) {
        key.reset();
        length = 0;
        if (gui) return true;
        key.reset(EVP_RSA_gen(bits));
        if (!key) return false;
        length = i2d_PUBKEY(key.get(),nullptr);
        if (length <= 0 || size_t(length)>publicKey.size()) return false;
        auto *ptr = publicKey.data();
        return i2d_PUBKEY(key.get(),&ptr) == length;
    }
    template<class Packet> bool encode(bool gui, const Packet &plain, Packet &wire) {
        if (gui) return transform(true,plain,wire);
        // Requests carry only a generation, timestamp and subscription flags.
        if (length<=0 || plain.length<=0 || size_t(plain.length)>plain.bytes.size() ||
            size_t(length)+plain.length > wire.bytes.size()) return false;
        std::memcpy(wire.bytes.data(),publicKey.data(),length);
        std::memcpy(wire.bytes.data()+length,plain.bytes.data(),plain.length);
        wire.length = length+plain.length;
        return true;
    }
    template<class Packet> bool decode(bool gui, const Packet &wire, Packet &plain) {
        if (!gui) return transform(false,wire,plain);
        constexpr int header = 24;
        if (wire.length<=header || size_t(wire.length)>wire.bytes.size() ||
            !import(wire.bytes.data(),wire.length-header)) return false;
        plain.length = header;
        std::memcpy(plain.bytes.data(),wire.bytes.data()+wire.length-header,header);
        return true;
    }
};
} // namespace allplay
