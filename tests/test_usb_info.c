#define _GNU_SOURCE
#include "usb_info.h"
#include "usb_source.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void put(int root, const char *path, const char *value) {
    int fd = openat(root, path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    assert(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    assert(!close(fd));
}

static char *info(int root, const char *qt, bool *complete) {
    char *result = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&result, &size);
    assert(out && usb_info(out, root, qt, complete) && !fclose(out));
    assert(size > 2 && result[0] == '{' && result[size-1] == '}');
    return result;
}

static void test_source(int root) {
    assert(!symlinkat("/usr/tesla/UI/bin", root, "etc/bin"));
    assert(!symlinkat("../../../../../../etc/customer-version", root, "etc/clamped"));
    assert(!symlinkat("loop", root, "etc/loop"));
    const char *const paths[] = {
        "/etc/bin/customerVersion.txt", "/etc/clamped", "/etc/./customer-version"
    };
    for (size_t i = 0; i < sizeof paths / sizeof *paths; ++i) {
        int fd = usb_source(root, paths[i]);
        assert(fd >= 0);
        char buf[256];
        assert(usb_source_path(root, fd, buf, sizeof buf));
        assert(!strcmp(buf, "/etc/customer-version"));
        assert(!usb_source_path(root, fd, buf, 4) && errno == ENAMETOOLONG);
        assert(!close(fd));
    }
    assert(usb_source(root, "/etc/loop") == -1 && errno == ELOOP);
    assert(usb_source(root, "/etc") == -1);
    assert(usb_source(root, "etc/customer-version") == -1);
    assert(usb_source(root, "/../../proc/self/stat") == -1);
    int outside = open("/", O_RDONLY | O_DIRECTORY);
    char buf[256];
    assert(outside >= 0 && !usb_source_path(root, outside, buf, sizeof buf));
    assert(!close(outside));
    assert(!unlinkat(root, "etc/bin", 0));
    assert(!unlinkat(root, "etc/clamped", 0));
    assert(!unlinkat(root, "etc/loop", 0));
}

int main(void) {
    char dir[] = "/tmp/allplay-usb-info-XXXXXX";
    assert(mkdtemp(dir));
    int root = open(dir, O_RDONLY | O_DIRECTORY);
    assert(root >= 0);
    bool complete = true;
    char *json = info(root, NULL, &complete);
    assert(!complete);
    assert(strstr(json, "\"qt_version\":null") && strstr(json, "\"build_region\":null"));
    assert(strstr(json, "\"firmware_version\":null"));
    assert(strstr(json, "\"/etc/customer-version\":null") && strstr(json, "\"architecture\":"));
    free(json);

    const char *const dirs[] = {"etc", "proc", "usr", "usr/tesla", "usr/tesla/UI", "usr/tesla/UI/bin"};
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; ++i) assert(!mkdirat(root, dirs[i], 0755));
    put(root, "proc/cpuinfo",
        "processor\t: 0\nvendor_id\t: AuthenticAMD\ncpu family : 23\nmodel: 24\n"
        "model name : Test \"CPU\" \\ 中文\nstepping : 1\nmicrocode : 0x123\n"
        "Serial : DO_NOT_EXPORT\n\nprocessor: 1\nmodel name: SECOND_PROCESSOR\n");
    put(root, "etc/product-release", "  feature-2026.26.200-fsd-CN-69085-4210305de6\r\n");
    put(root, "etc/product-platform", "infoz\n");
    put(root, "etc/product-variants", "3y\n");
    put(root, "etc/customer-version", "2026.26.200.11\n");
    assert(!symlinkat("../../../../etc/customer-version", root, "usr/tesla/UI/bin/customerVersion.txt"));
    put(root, "usr/tesla/UI/bin/version.txt", "feature-2026.26-row-1\n");
    test_source(root);
    json = info(root, "/usr/lib/libQtCore.so.4.8.7", &complete);
    assert(complete);
    assert(strstr(json, "\"model_name\":\"Test \\\"CPU\\\" \\\\ 中文\""));
    assert(strstr(json, "\"family\":\"23\"") && strstr(json, "\"model\":\"24\""));
    assert(strstr(json, "\"microcode\":\"0x123\"") && strstr(json, "\"stepping\":\"1\""));
    assert(!strstr(json, "DO_NOT_EXPORT") && !strstr(json, "SECOND_PROCESSOR"));
    assert(strstr(json, "\"platform\":\"infoz\"") && strstr(json, "\"variants\":\"3y\""));
    assert(strstr(json, "\"build_region\":\"cn\"") && strstr(json, "\"qt_version\":\"4.8.7\""));
    assert(strstr(json, "\"firmware_version\":\"2026.26.200.11\""));
    assert(strstr(json, "\"/etc/customer-version\":\"2026.26.200.11\\u000a\""));
    assert(strstr(json, "\"/usr/tesla/UI/bin/customerVersion.txt\":\"2026.26.200.11\\u000a\""));
    assert(strstr(json, "\"/usr/tesla/UI/bin/version.txt\":\"feature-2026.26-row-1\\u000a\""));
    free(json);
    assert(!unlinkat(root, "etc/product-release", 0));
    json = info(root, "libQtCore.so.4", &complete);
    assert(!complete);
    assert(strstr(json, "\"build_region\":\"row\"") && strstr(json, "\"qt_version\":null"));
    free(json);
    json = info(root, NULL, &complete);
    assert(!complete);
    free(json);
    assert(!unlinkat(root, "proc/cpuinfo", 0));
    json = info(root, "libQtCore.so.4.8.7", &complete);
    assert(!complete);
    free(json);
    put(root, "proc/cpuinfo", "vendor_id: test\nmodel name: \n");
    json = info(root, "libQtCore.so.4.8.7", &complete);
    assert(!complete);
    free(json);
    assert(!unlinkat(root, "proc/cpuinfo", 0));
    assert(!unlinkat(root, "usr/tesla/UI/bin/version.txt", 0));
    put(root, "usr/tesla/UI/bin/version.txt", "build-2026.26.200\n");
    assert(!unlinkat(root, "usr/tesla/UI/bin/customerVersion.txt", 0));
    put(root, "usr/tesla/UI/bin/customerVersion.txt", " \t2026.26.200.12 \r\n");
    put(root, "proc/cpuinfo", "CPU implementer : 0x41\nCPU part : 0xd03\nCPU revision : 2");
    json = info(root, "libQtCore.so.4.8.7", &complete);
    assert(complete && strstr(json, "\"build_region\":null"));
    assert(strstr(json, "\"firmware_version\":\"2026.26.200.11\""));
    assert(strstr(json, "\"part\":\"0xd03\"") && strstr(json, "\"revision\":\"2\""));
    free(json);
    assert(!unlinkat(root, "etc/customer-version", 0));
    json = info(root, "libQtCore.so.4.8.7", &complete);
    assert(!complete && strstr(json, "\"firmware_version\":\"2026.26.200.12\""));
    assert(strstr(json, "\"/usr/tesla/UI/bin/customerVersion.txt\":\" \\u00092026.26.200.12 \\u000d\\u000a\""));
    free(json);
    put(root, "etc/customer-version", " \r\n");
    json = info(root, "libQtCore.so.4.8.7", NULL);
    assert(strstr(json, "\"firmware_version\":\"2026.26.200.12\""));
    free(json);

    size_t size = 0;
    FILE *out = open_memstream(&json, &size);
    assert(out && usb_json_string(out, "\001\t\n\xff\xe0\x80\x80\xf0\x90") && !fclose(out));
    assert(!strcmp(json, "\"\\u0001\\u0009\\u000a\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\""));
    free(json);
    const char *const files[] = {"proc/cpuinfo", "etc/product-platform", "etc/product-variants",
                                 "etc/customer-version", "usr/tesla/UI/bin/customerVersion.txt",
                                 "usr/tesla/UI/bin/version.txt"};
    for (size_t i = 0; i < sizeof files / sizeof *files; ++i) assert(!unlinkat(root, files[i], 0));
    for (size_t i = sizeof dirs / sizeof *dirs; i; --i) assert(!unlinkat(root, dirs[i-1], AT_REMOVEDIR));
    assert(!close(root) && !rmdir(dir));
    return 0;
}
