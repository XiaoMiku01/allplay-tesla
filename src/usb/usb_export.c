#define _GNU_SOURCE
#define OPENSSL_API_COMPAT 0x10100000L
#include "usb_export.h"
#include "usb_info.h"
#include "usb_output.h"
#include "usb_source.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/sha.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define UI "/usr/tesla/UI/"

struct binary {
    const char *path;
    const char *alias;
    const char *alternate;
};

static const struct binary binaries[] = {
    {UI "lib/libQtCarGUI.so.1.0.0", UI "lib/libQtCarGUI.so.1", UI "lib/libQtCarGUI.so"},
    {UI "lib/libQtCarUIFramework.so.1.0.0", UI "lib/libQtCarUIFramework.so.1",
        UI "lib/libQtCarUIFramework.so"},
    {"/usr/lib/libQtCore.so.4.8.7", "/usr/lib/libQtCore.so.4", "/usr/lib/libQtCore.so"},
    {"/lib/libc.so.6", NULL, "/usr/lib/libc.so.6"},
    {UI "bin/QtCar", NULL, NULL}
};

// Use the SHA-256 primitive directly so the static helper needs no OpenSSL
// providers, configuration or dynamic loader on the vehicle.
static bool digest(int in, int out, off_t size, unsigned char hash[SHA256_DIGEST_LENGTH]) {
    SHA256_CTX ctx;
    if (!SHA256_Init(&ctx) || lseek(in, 0, SEEK_SET) < 0) return false;
    unsigned char buf[128 * 1024];
    off_t total = 0;
    for (;;) {
        ssize_t n = read(in, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || total + n > size) return false;
        if (!n) break;
        if (!SHA256_Update(&ctx, buf, n) || (out >= 0 && !usb_write_all(out, buf, n))) return false;
        total += n;
    }
    return total == size && SHA256_Final(hash, &ctx);
}

static bool copy_binary(int dir, int src, const char *name, off_t size,
                        unsigned char hash[SHA256_DIGEST_LENGTH]) {
    int old = usb_existing(dir, name, size);
    if (old >= 0) {
        unsigned char previous[SHA256_DIGEST_LENGTH];
        bool same = digest(old, -1, size, previous) && digest(src, -1, size, hash) &&
                    !memcmp(hash, previous, sizeof previous);
        close(old);
        if (same) return true;
    }
    // Leave space for the manifest and avoid consuming the last free blocks.
    struct statvfs fs;
    if (fstatvfs(dir, &fs) || !fs.f_frsize ||
        fs.f_bavail <= ((uint64_t)size + 1024 * 1024) / fs.f_frsize) return false;
    int out = usb_stage(dir, name);
    return out >= 0 && usb_publish(dir, out, name, digest(src, out, size, hash), true);
}

static const char *basename_of(const char *path) {
    return strrchr(path, '/') + 1;
}

static bool export_binary(int rootfd, int dir, const struct binary *file, FILE *json,
                          FILE *sums, char qt_path[PATH_MAX]) {
    int src = file->alias ? usb_source(rootfd, file->alias) : -1;
    if (src < 0) src = usb_source(rootfd, file->path);
    if (src < 0 && file->alternate) src = usb_source(rootfd, file->alternate);
    char resolved[PATH_MAX];
    const char *path = file->path;
    if (src >= 0 && usb_source_path(rootfd, src, resolved, sizeof resolved))
        path = resolved;
    const char *name = basename_of(file->path);
    // Use the actual versioned filename for Qt libraries on other builds.
    const char *so = strstr(name, ".so.");
    if (so && file->alias && src >= 0) {
        size_t n = so + 4 - name;
        const char *real = basename_of(path);
        if (!strncmp(real, name, n) && real[n] &&
            strspn(real + n, "0123456789.") == strlen(real + n)) name = real;
        if (!strncmp(name, "libQtCore.so.", 13)) strcpy(qt_path, path);
    }
    fputs("{\"source\":", json);
    usb_json_string(json, path);
    fputs(",\"name\":", json);
    usb_json_string(json, name);
    struct stat st;
    unsigned char hash[SHA256_DIGEST_LENGTH];
    char magic[4];
    const char *error = NULL;
    if (src < 0) error = "source unavailable";
    else if (fstat(src, &st) || pread(src, magic, sizeof magic, 0) != sizeof magic ||
             memcmp(magic, "\177ELF", 4)) error = "invalid ELF source";
    else if (!copy_binary(dir, src, name, st.st_size, hash)) error = "copy or verification failed";
    if (src >= 0) close(src);
    if (error) {
        fprintf(json, ",\"error\":\"%s\"}", error);
        return false;
    }
    char hex[SHA256_DIGEST_LENGTH * 2 + 1];
    for (size_t i = 0; i < sizeof hash; ++i) snprintf(hex + 2 * i, 3, "%02x", hash[i]);
    fprintf(json, ",\"size\":%lld,\"sha256\":\"%s\"}", (long long)st.st_size, hex);
    fprintf(sums, "%s  %s\n", hex, name);
    return true;
}

static bool snapshot(int rootfd, int dir) {
    char *manifest = NULL, *checksums = NULL;
    size_t length = 0, bytes = 0;
    FILE *json = open_memstream(&manifest, &length);
    FILE *sums = open_memstream(&checksums, &bytes);
    bool complete = false;
    if (json && sums) {
        complete = true;
        char qt[PATH_MAX] = "";
        fputs("{\n  \"files\":[", json);
        for (size_t i = 0; i < sizeof binaries / sizeof *binaries; ++i) {
            fputs(i ? ",\n    " : "\n    ", json);
            if (!export_binary(rootfd, dir, &binaries[i], json, sums, qt)) complete = false;
        }
        bool sums_ok = !ferror(sums);
        if (fclose(sums) || !sums_ok || !usb_save(dir, "SHA256SUMS", checksums, bytes))
            complete = false;
        sums = NULL;
        fputs("\n  ],\n  \"system\":", json);
        bool info_complete = false;
        if (!usb_info(json, rootfd, *qt ? qt : NULL, &info_complete) || !info_complete) complete = false;
        fprintf(json, ",\n  \"complete\":%s\n}\n", complete ? "true" : "false");
        bool json_ok = !ferror(json);
        if (fclose(json) || !json_ok || !usb_save(dir, "manifest.json", manifest, length))
            complete = false;
        json = NULL;
    }
    if (json) fclose(json);
    if (sums) fclose(sums);
    free(manifest);
    free(checksums);
    return complete;
}

bool usb_export(int rootfd, int volume) {
    int dir = usb_directory(volume, "allplay-debug");
    if (dir < 0) return false;
    bool ok = snapshot(rootfd, dir);
    close(dir);
    return ok;
}
