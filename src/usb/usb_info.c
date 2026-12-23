#define _GNU_SOURCE
#include "usb_info.h"
#include "usb_source.h"

#include <string.h>
#include <strings.h>
#include <sys/utsname.h>
#include <unistd.h>

// Only copy complete UTF-8 sequences. A bad byte in a build label must
// not make the entire manifest unreadable.
static unsigned utf8_length(const unsigned char *s) {
    if (*s < 0xc2 || *s > 0xf4) return 0;
    unsigned n = *s < 0xe0 ? 2 : *s < 0xf0 ? 3 : 4;
    for (unsigned i = 1; i < n; ++i)
        if ((s[i] & 0xc0) != 0x80) return 0;
    if ((*s == 0xe0 && s[1] < 0xa0) || (*s == 0xed && s[1] >= 0xa0) ||
        (*s == 0xf0 && s[1] < 0x90) || (*s == 0xf4 && s[1] >= 0x90)) return 0;
    return n;
}

bool usb_json_string(FILE *out, const char *value) {
    if (!value) return fputs("null", out) >= 0;
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', out);
            fputc(*p, out);
        } else if (*p < 0x20) {
            fprintf(out, "\\u%04x", (unsigned)*p);
        } else if (*p < 0x80) {
            fputc(*p, out);
        } else {
            unsigned n = utf8_length(p);
            if (!n) {
                fputs("\\ufffd", out);
                continue;
            }
            if (fwrite(p, 1, n, out) != n) return false;
            p += n - 1;
        }
    }
    return fputc('"', out) != EOF && !ferror(out);
}

static FILE *source(int rootfd, const char *path) {
    int fd = usb_source(rootfd, path);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "r");
    if (!f) close(fd);
    return f;
}

static char *text(int rootfd, const char *path, char *buf, size_t size) {
    FILE *f = source(rootfd, path);
    if (!f) return NULL;
    size_t n = fread(buf, 1, size, f);
    bool ok = !ferror(f) && n < size && !memchr(buf, 0, n);
    fclose(f);
    if (!ok) return NULL;
    buf[n] = 0;
    return buf;
}

static char *trim(char *s) {
    if (!s) return NULL;
    const char *spaces = " \t\r\n";
    s += strspn(s, spaces);
    size_t n = strlen(s);
    while (n && strchr(spaces, s[n-1])) s[--n] = 0;
    return n ? s : NULL;
}

// Never dump /proc/cpuinfo wholesale. The first processor supplies the
// model and revision. Omit IDs, serial numbers and changing measurements.
static bool cpu_info(FILE *out, int rootfd, const char *architecture) {
    struct { const char *label, *key, *value; } fields[] = {
        {"vendor_id", "vendor_id", NULL}, {"model name", "model_name", NULL},
        {"cpu family", "family", NULL}, {"model", "model", NULL},
        {"stepping", "stepping", NULL}, {"microcode", "microcode", NULL},
        {"CPU implementer", "implementer", NULL}, {"CPU variant", "variant", NULL},
        {"CPU part", "part", NULL}, {"CPU revision", "revision", NULL}
    };
    char buf[4096];
    FILE *f = source(rootfd, "/proc/cpuinfo");
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 2, f);
        if (feof(f)) buf[n++] = '\n';
        fclose(f);
        buf[n] = 0;
        char *line = buf, *end;
        while ((end = strchr(line, '\n'))) {
            *end = 0;
            char *key = trim(line);
            if (!key) break;
            line = end + 1;
            char *value = strchr(key, ':');
            if (!value) continue;
            *value++ = 0;
            key = trim(key);
            for (size_t i = 0; key && i < sizeof fields / sizeof *fields; ++i)
                if (!strcmp(key, fields[i].label)) fields[i].value = trim(value);
        }
    }
    fputs("{\"architecture\":", out);
    usb_json_string(out, architecture);
    bool has_model = false;
    for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i) {
        if (!fields[i].value) continue;
        const char *key = fields[i].key;
        if (!strcmp(key, "model_name") || !strcmp(key, "model") || !strcmp(key, "part"))
            has_model = true;
        fprintf(out, ",\"%s\":", key);
        usb_json_string(out, fields[i].value);
    }
    fputc('}', out);
    return has_model;
}

static const char *qt_version(const char *path) {
    if (!path) return NULL;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *prefix = "libQtCore.so.";
    if (strncmp(base, prefix, strlen(prefix))) return NULL;
    const char *version = base + strlen(prefix), *p = version;
    for (int part = 0; part < 3; ++part) {
        size_t n = strspn(p, "0123456789");
        if (!n) return NULL;
        p += n;
        if (part < 2 && *p++ != '.') return NULL;
    }
    return *p ? NULL : version;
}

// Report only an explicit build tag, never infer a region from locale.
static const char *region(const char *release) {
    static const char *const tags[] = {"cn", "row", "eu", "na", "us", "apac", "jp", "kr"};
    const char *sep = "-_/ \t\r\n";
    while (release && *release) {
        release += strspn(release, sep);
        size_t n = strcspn(release, sep);
        for (size_t i = 0; i < sizeof tags / sizeof *tags; ++i)
            if (n == strlen(tags[i]) && !strncasecmp(release, tags[i], n)) return tags[i];
        release += n;
    }
    return NULL;
}

bool usb_info(FILE *out, int rootfd, const char *qt_path, bool *info_complete) {
    struct utsname host;
    bool known = uname(&host) == 0;
    fputs("{\"cpu\":", out);
    bool has_cpu = cpu_info(out, rootfd, known ? host.machine : NULL);
    fputs(",\"kernel_release\":", out);
    usb_json_string(out, known ? host.release : NULL);
    const char *qt = qt_version(qt_path);
    fputs(",\"qt_version\":", out);
    usb_json_string(out, qt);

    static const struct { const char *key, *path; } product[] = {
        {"product_release", "/etc/product-release"}, {"platform", "/etc/product-platform"},
        {"variants", "/etc/product-variants"}, {"release_scope", "/etc/release-scope"},
        {"build_date", "/etc/build-date"}
    };
    const char *tag = NULL;
    char buf[4096];
    for (size_t i = 0; i < sizeof product / sizeof *product; ++i) {
        char *value = trim(text(rootfd, product[i].path, buf, sizeof buf));
        if (!strcmp(product[i].key, "product_release")) tag = region(value);
        fprintf(out, ",\"%s\":", product[i].key);
        usb_json_string(out, value);
    }
    static const char *const files[] = {
        "/etc/customer-version", "/usr/tesla/UI/bin/customerVersion.txt", "/usr/tesla/UI/bin/version.txt"
    };
    bool complete = known && has_cpu && qt;
    char firmware[sizeof buf] = "";
    fputs(",\"version_files\":{", out);
    for (size_t i = 0; i < sizeof files / sizeof *files; ++i) {
        // Preserve the original text, including the final newline.
        char *value = text(rootfd, files[i], buf, sizeof buf);
        fprintf(out, "%s\"%s\":", i ? "," : "", files[i]);
        usb_json_string(out, value);
        value = trim(value);
        if (!value) complete = false;
        else if (i < 2 && !*firmware) strcpy(firmware, value);
        if (!tag) tag = region(value);
    }
    if (info_complete) *info_complete = complete;
    fputs("},\"firmware_version\":", out);
    usb_json_string(out, *firmware ? firmware : NULL);
    fputs(",\"build_region\":", out);
    usb_json_string(out, tag);
    return fputc('}', out) != EOF && !ferror(out);
}
