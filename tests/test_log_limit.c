#define _POSIX_C_SOURCE 200809L
#include "carplay_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "log limit test failed at line %d: %s\n", __LINE__, #expr); \
    exit(1); } } while (0)

static void apply_limit(int fd, off_t limit) {
    int saved = dup(STDERR_FILENO);
    CHECK(saved >= 0);
    CHECK(dup2(fd, STDERR_FILENO) == STDERR_FILENO);
    carplay_limit_log(limit);
    CHECK(dup2(saved, STDERR_FILENO) == STDERR_FILENO);
    CHECK(close(saved) == 0);
}

static void check_file(off_t limit) {
    FILE *file = tmpfile();
    CHECK(file);
    int fd = fileno(file);
    struct stat st;
    CHECK(lseek(fd, limit - 1, SEEK_SET) == limit - 1);
    CHECK(write(fd, "a", 1) == 1);
    apply_limit(fd, limit);
    CHECK(fstat(fd, &st) == 0 && st.st_size == limit);
    CHECK(lseek(fd, 0, SEEK_CUR) == limit);

    CHECK(write(fd, "b", 1) == 1);
    apply_limit(fd, limit);
    CHECK(fstat(fd, &st) == 0 && st.st_size == 0);
    CHECK(lseek(fd, 0, SEEK_CUR) == 0);
    CHECK(write(fd, "c", 1) == 1);
    CHECK(fstat(fd, &st) == 0 && st.st_size == 1);
    char byte;
    CHECK(pread(fd, &byte, 1, 0) == 1 && byte == 'c');
    CHECK(fclose(file) == 0);
}

int main(void) {
    check_file(CARPLAY_LOG_LIMIT);
    check_file(CARPLAY_LAB_LOG_LIMIT);

    int ends[2];
    CHECK(pipe(ends) == 0);
    CHECK(write(ends[1], "a", 1) == 1);
    apply_limit(ends[1], 0);
    CHECK(write(ends[1], "b", 1) == 1);
    CHECK(close(ends[1]) == 0);
    char bytes[2];
    CHECK(read(ends[0], bytes, 2) == 2 && bytes[0] == 'a' && bytes[1] == 'b');
    CHECK(close(ends[0]) == 0);
    puts("PASS log size limits, truncation, resumed writes and pipes");
    return 0;
}
