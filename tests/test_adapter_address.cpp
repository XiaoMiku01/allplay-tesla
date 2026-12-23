// Private snapshot and the real /info plist builder. No system bus or radio.
#include "adapter_address.h"
#include "airplay/info.h"

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
constexpr auto path = "allplay-rootd.adapter";
constexpr auto first = "02:11:22:33:44:55";
constexpr auto second = "06:AB:CD:EF:00:12";

void checkInfo(const core::airplay::DeviceInfo &info, const char *expected) {
    using namespace core::bplist;
    auto bytes = core::airplay::buildInfoPlist(info);
    auto root = parse(bytes.data(), bytes.size());
    assert(root && strOf(dictGet(root, "deviceID")) == info.deviceId);
    auto ids = dictGet(root, "bluetoothIDs");
    if (expected)
        assert(ids && ids->array.size() == 1 && strOf(arrGet(ids, 0)) == expected);
    else
        assert(!ids);
}

void formats() {
    char mac[18];
    for (auto value : {second, "06abcdef0012", "06-ab-CD-EF-00-12", "06:ab:cd:ef:00:12"})
        assert(allplay_normalize_address(value, mac) && !std::strcmp(mac, second));
    for (auto value : {"", "00:00:00:00:00:00", "ffffffffffff", "FF-FF-FF-FF-FF-FF",
                       "06:ab-CD:EF:00:12", "06_ab_cd_ef_00_12", "06:AB:CG:EF:00:12",
                       "06:AB:CD:EF:00:12 ", "06ABCDEF001", "06AB:DEF0012"}) {
        std::strcpy(mac, first);
        assert(!allplay_normalize_address(value, mac) && !mac[0]);
    }
    assert(!allplay_normalize_address(nullptr, mac) && !mac[0]);
}
} // namespace

int main() {
    formats();
    char dir[] = "/tmp/allplay-adapter-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    umask(0077);
    core::airplay::DeviceInfo info;
    info.deviceId = "test-device";
    info.btMac = "02:00:00:00:00:01";
    checkInfo(info, info.btMac.c_str()); // Legacy lab receiver supplies its own MAC.
    info.readBtMac = [] {
        char mac[18] = "stale";
        bool valid = allplay_read_address(path, mac);
        assert(valid == (mac[0] != 0));
        return std::string(mac);
    };
    checkInfo(info, nullptr); // The receiver may start before rootd.

    pid_t child = fork();
    assert(child >= 0);
    if (!child) _exit(allplay_publish_address(path, second, getegid()) ? 0 : 1);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(!access(path, F_OK));
    checkInfo(info, nullptr); // No stale address after unclean shutdown.

    assert(allplay_publish_address(path, first, getegid()));
    checkInfo(info, first);
    struct stat before, after;
    assert(!stat(path, &before) && before.st_gid == getegid() && (before.st_mode & 0777) == 0640);
    assert(allplay_publish_address(path, first, getegid()));
    assert(!stat(path, &after) && before.st_ino == after.st_ino);
    int old = open(path, O_RDONLY);
    assert(old >= 0 && allplay_publish_address(path, "06abcdef0012", getegid()));
    checkInfo(info, second);
    char line[18];
    assert(read(old, line, sizeof line) == sizeof line && !memcmp(first, line, 17) && line[17] == '\n');
    assert(!close(old));

    assert(!symlink(path, "link"));
    assert(!allplay_read_address("link", line) && !line[0]);
    assert(!unlink("link"));
    assert(!chmod(path, 0660));
    checkInfo(info, nullptr);
    assert(!chmod(path, 0640));
    int bad = open(path, O_WRONLY);
    assert(bad >= 0 && write(bad, "X", 1) == 1 && !close(bad));
    checkInfo(info, nullptr);
    assert(allplay_publish_address(path, second, getegid()));
    checkInfo(info, second);
    assert(!allplay_publish_address(path, "invalid", getegid()));
    checkInfo(info, nullptr);
    assert(allplay_publish_address(path, first, getegid()));
    assert(allplay_publish_address(path, nullptr, getegid()));
    checkInfo(info, nullptr);
    assert(!chdir("/") && !rmdir(dir));
}
