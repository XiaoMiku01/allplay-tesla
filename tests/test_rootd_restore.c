// No kernel policy access. Use a private directory, mock profile data and loader.
#define _GNU_SOURCE
#include "rootd_restore.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "restore test failed at %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define DIR "profiles/usr.tesla.UI.bin.QtCar.498"
#define RAW DIR "/raw_data"
#define MODE DIR "/mode"

static void put(const char *file, const char *text) {
    FILE *f = fopen(file, "w");
    CHECK(f && fputs(text, f) >= 0 && !fclose(f));
}

static void check(const char *text) {
    FILE *f = fopen(RAW, "r");
    char line[64];
    CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, text) && !fclose(f));
}

static void legacy(void) {
    put(MODE, "complain\n");
    put("current", "legacy");
}

int main(void) {
    char tmp[] = "/tmp/allplay-restore.XXXXXX";
    CHECK(mkdtemp(tmp) && !chdir(tmp));
    CHECK(!mkdir("profiles", 0700) && !mkdir(DIR, 0700));
    put(DIR "/name", "/usr/tesla/UI/bin/QtCar\n");
    put(MODE, "enforce\n");
    put("factory", "factory");
    put("current", "factory");
    CHECK(!symlink("../../current", RAW));
    put("parser", "#!/bin/sh\nset -eu\n"
        "[ \"$1\" = -B ] && [ \"$2\" = -r ] || exit 2\n"
        "test ! -f fail || exit 1\n"
        "test ! -f ignore || exit 0\n"
        "cat \"$3\" > current\n"
        "echo enforce > " MODE "\n"
        "echo called >> activity\n");
    CHECK(!chmod("parser", 0700));
    rootd_restore_start();
    rootd_restore_tick(100, 200, 0, false);
    rootd_restore_tick(100, 200, 500, true);
    check("factory");
    CHECK(access("activity", F_OK) < 0 && errno == ENOENT);

    // An enforcing profile is factory only when its raw_data matches the
    // trusted compiled factory file that is read at runtime.
    put(MODE, "enforce\n");
    put("current", "legacy");
    rootd_restore_start();
    check("legacy");
    CHECK(access("activity", F_OK) < 0);

    // A QtCar complain profile is treated as the legacy profile.
    put(MODE, "complain\n");
    put("current", "administrator");
    rootd_restore_start();
    check("factory");

    legacy();
    rootd_restore_start();
    check("factory");
    CHECK(!access("activity", F_OK));
    rootd_restore_tick(100, 200, 100, false);
    legacy();
    rootd_restore_tick(100, 200, 150, true);
    check("factory");
    legacy();
    rootd_restore_tick(0, 0, 160, false);
    check("factory");
    legacy();
    rootd_restore_tick(0, 0, 10160, false);
    check("factory");

    // A false-success parser or bad factory file never counts as restored.
    legacy();
    put("ignore", "");
    CHECK(!rootd_restore_close());
    check("legacy");
    CHECK(!unlink("ignore"));
    put("fail", "");
    CHECK(!rootd_restore_close());
    CHECK(!unlink("fail"));
    CHECK(!chmod("factory", 0666));
    CHECK(!rootd_restore_close());
    CHECK(!chmod("factory", 0600));
    rootd_restore_tick(0, 0, 21000, false);
    check("factory");
    legacy();
    CHECK(rootd_restore_close());
    check("factory");

    CHECK(!unlink("parser") && !unlink(RAW) && !unlink(MODE) && !unlink(DIR "/name"));
    CHECK(!unlink("factory") && !unlink("activity") && !unlink("current"));
    CHECK(!rmdir(DIR) && !rmdir("profiles") && !chdir("/") && !rmdir(tmp));
    puts("PASS recovery of legacy QtCar policy, runtime factory comparison, retry and verification");
    return 0;
}
