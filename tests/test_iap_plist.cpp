#include "bplist/bplist.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(test) do { if (!(test)) { \
    std::fprintf(stderr, "iAP plist test failed at line %d: %s\n", __LINE__, #test); \
    std::abort(); \
} } while (false)

namespace {
using namespace core::bplist;
using Bytes = std::vector<uint8_t>;

Bytes command(const Bytes& payload)
{
    return serialize(dict({
        {"type", str("iAPSendMessage")},
        {"params", dict({{"data", core::bplist::data(payload)}})}
    }));
}

uint64_t readBigEndian(const uint8_t* p, size_t width)
{
    uint64_t value = 0;
    for (size_t i = 0; i < width; ++i) value = (value << 8) | p[i];
    return value;
}

void checkWidth(size_t length, size_t tableStart, size_t width)
{
    Bytes payload(length);
    for (size_t i = 0; i < length; ++i) payload[i] = uint8_t(i);
    const auto p = command(payload);
    // Our reader alone would accept an undersized offset table. Check the
    // actual trailer and each offset independently of that reader.
    constexpr size_t offsets[] = {8, 13, 18, 33, 40, 43, 48};
    CHECK(p.size() == tableStart + 7 * width + 32);
    const auto* trailer = p.data() + p.size() - 32;
    CHECK(trailer[6] == width && trailer[7] == 1);
    CHECK(readBigEndian(trailer + 8, 8) == 7);
    CHECK(readBigEndian(trailer + 16, 8) == 0);
    CHECK(readBigEndian(trailer + 24, 8) == tableStart);
    const auto* entry = p.data() + tableStart;
    for (size_t offset : offsets) {
        CHECK(readBigEndian(entry, width) == offset);
        entry += width;
    }
    const auto msg = parse(p.data(), p.size());
    CHECK(strOf(dictGet(msg, "type")) == "iAPSendMessage");
    CHECK(dataOf(dictGet(dictGet(msg, "params"), "data")) == payload);
}
} // namespace

int main()
{
    // The DETECT command must remain byte-for-byte compatible with v16.
    static const unsigned char marker[] =
        "bplist00\xd2\x01\x03\x02\x04\x54" "type\x5e" "iAPSendMessage"
        "\x56" "params\xd1\x05\x06\x54" "data\x46\xff\x55\x02\x00\xee\x10"
        "\x08\x0d\x12\x21\x28\x2b\x30"
        "\0\0\0\0\0\0\x01\x01\0\0\0\0\0\0\0\x07"
        "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\x37";
    CHECK(command({0xff, 0x55, 2, 0, 0xee, 0x10}) == Bytes(marker, marker + sizeof(marker) - 1));
    checkWidth(9, 58, 1);    // ACK
    checkWidth(29, 80, 1);   // SYN
    checkWidth(204, 255, 1);
    checkWidth(205, 256, 2);
    checkWidth(387, 439, 2); // v16 identification, unfragmented
    checkWidth(65483, 65535, 2);
    checkWidth(65484, 65536, 4);
    checkWidth(65535, 65587, 4);
    checkWidth(65536, 65590, 4);
    std::puts("iAP event plist offsets and payloads passed");
}
