// A single outgoing iAP2 call per worker. The vendor library owns threads,
// process-wide callbacks and handles. Never recycle them across calls.
#define _GNU_SOURCE
#include "bsa.h"
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

// BSA0107_00.63.28 x86_64. Layouts and callback ownership follow the
// original AllPlay BSA probe (30176aa). No security agent or bond database.
typedef void (*Callback)(uint8_t event, const void *message);
typedef struct { char directory[104]; Callback callback; } Manager;
typedef struct { Callback callback; } Gateway;
typedef struct {
    uint8_t peer[6], service, security;
    char name[35];
    uint8_t pad;
    uint16_t length, reserved;
    uint8_t uuid[16];
} Dial;
typedef struct {
    uint16_t status;
    uint8_t peer[6], service, reserved;
    uint16_t handle;
    uint8_t channel;
} Opened;
typedef struct { uint16_t event, length, offset, channel; } Buffer;
_Static_assert(sizeof(Manager) == 112 && sizeof(Gateway) == 8, "BSA management ABI");
_Static_assert(sizeof(Dial) == 64 && offsetof(Dial, uuid) == 48, "BSA DG ABI");
_Static_assert(sizeof(Opened) == 14 && offsetof(Opened, channel) == 12 && sizeof(Buffer) == 8,
               "BSA UIPC ABI");

#define CALLS(X) X(MgtOpen, Manager) X(MgtClose, uint32_t) X(DgEnable, Gateway) \
                 X(DgOpen, Dial) X(DgClose, uint16_t) X(DgDisable, uint8_t)
#define STREAM(X) X(uint8_t, UIPC_Open, (uint8_t, void (*)(Buffer *))) \
    X(void, UIPC_Close, (uint8_t)) X(uint8_t, UIPC_Ioctl, (uint8_t, int, void *)) \
    X(uint32_t, UIPC_Read, (uint8_t, uint16_t *, uint8_t *, uint16_t)) \
    X(uint8_t, UIPC_SendBuf, (uint8_t, Buffer *)) \
    X(void *, GKI_getbuf, (uint16_t)) X(void, GKI_freebuf, (void *))
static struct {
#define DECLARE(name, type) uint16_t (*name##Init)(type *); uint16_t (*name)(type *);
    CALLS(DECLARE)
#undef DECLARE
#define ENTRY(type, name, args) type (*name)args;
    STREAM(ENTRY)
#undef ENTRY
} api;

static bool build_id(const char *path, const char *id) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    Elf64_Ehdr eh;
    bool ok = false;
    if (pread(fd, &eh, sizeof eh, 0) == sizeof eh &&
        !memcmp(eh.e_ident, ELFMAG, SELFMAG) && eh.e_ident[EI_CLASS] == ELFCLASS64 &&
        eh.e_machine == EM_X86_64 && eh.e_phentsize == sizeof(Elf64_Phdr) &&
        eh.e_phnum < 128) {
        for (int i=0; i<eh.e_phnum && !ok; ++i) {
            Elf64_Phdr ph;
            if (pread(fd, &ph, sizeof ph, eh.e_phoff + i * sizeof ph) != sizeof ph) break;
            if (ph.p_type != PT_NOTE || ph.p_filesz > 4096) continue;
            uint8_t buf[4096];
            if (pread(fd, buf, ph.p_filesz, ph.p_offset) != (ssize_t)ph.p_filesz) break;
            for (size_t n=0; n+sizeof(Elf64_Nhdr)<=ph.p_filesz;) {
                Elf64_Nhdr note;
                memcpy(&note, buf+n, sizeof note);
                n += sizeof note;
                if (note.n_namesz > 4096 || note.n_descsz > 4096) break;
                size_t next = n + ((note.n_namesz+3)&~3u) + ((note.n_descsz+3)&~3u);
                if (next > ph.p_filesz) break;
                if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                    note.n_descsz == 20 && !memcmp(buf+n, "GNU", 4)) {
                    char hex[41];
                    for (int j=0; j<20; ++j) snprintf(hex+j*2, 3, "%02x", buf[n+4+j]);
                    ok = !strcmp(hex, id);
                    break;
                }
                n = next;
            }
        }
    }
    close(fd);
    return ok;
}

#define LIB "/usr/lib/libbsa.so"
bool atom_bsa_compatible(void) {
    return build_id(LIB, "33764391d5164e7777eabe535f00b1a8a57af96c") &&
           build_id("/usr/bin/bsa_server", "43319d4ccb69e9927edda805a3962bb262220cdf");
}

bool atom_bsa_load(void) {
    if (!atom_bsa_compatible()) return false;
    if (!dlopen("/usr/lib/libasound.so.2", RTLD_NOW|RTLD_GLOBAL) ||
        !dlopen("/usr/lib/libfdk-aac.so.2", RTLD_NOW|RTLD_GLOBAL)) return false;
    void *lib = dlopen(LIB, RTLD_NOW|RTLD_LOCAL);
    if (!lib) return false;
#define LOOKUP(field, symbol) do { \
        void *fn = dlsym(lib, symbol); \
        if (!fn) return false; \
        memcpy(&api.field, &fn, sizeof fn); \
    } while (0)
#define METHOD(name, type) LOOKUP(name##Init, "BSA_" #name "Init"); LOOKUP(name, "BSA_" #name);
    CALLS(METHOD)
#undef METHOD
#define ENTRY(type, name, args) LOOKUP(name, #name);
    STREAM(ENTRY)
#undef ENTRY
#undef LOOKUP
    return true;
}

enum { OPENED, CLOSED, IPC_CLOSE = 2, IPC_RX = 4, IPC_TX = 5, WANT_TX = 7, WANT_RX = 8 };
typedef struct { unsigned kind; Opened link; } Event;
static int events[2];
static atomic_bool lost, dg_closed, ipc_closed;

static void notify(Event e) {
    if (write(events[1], &e, sizeof e) != sizeof e) lost = true;
}

static void management(uint8_t kind, const void *data) {
    if (!kind || (kind == 1 && (!data || !*(const uint8_t *)data))) {
        lost = true;
        notify((Event){.kind=CLOSED});
    }
}

static void gateway(uint8_t kind, const void *data) {
    if (kind == OPENED && data) {
        Event e = {.kind=OPENED};
        memcpy(&e.link, data, sizeof e.link);
        notify(e);
    } else if (kind == CLOSED) {
        dg_closed = true;
        notify((Event){.kind=CLOSED});
    }
}

static void ready(Buffer *msg) {
    if (!msg) return;
    Event e = {.kind=msg->event, .link.channel=(uint8_t)msg->channel};
    api.GKI_freebuf(msg);
    if (e.kind == IPC_CLOSE) ipc_closed = true;
    if (e.kind == IPC_RX || e.kind == IPC_TX || e.kind == IPC_CLOSE) notify(e);
}

static long long clock_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static bool dial(int fd, const uint8_t peer[6], Opened *result) {
    static const uint8_t phone_iap[16] = {
        0,0,0,0,0xde,0xca,0xfa,0xde,0xde,0xca,0xde,0xaf,0xde,0xca,0xca,0xfe
    };
    Dial call = {0};
    if (api.DgOpenInit(&call)) return false;
    memcpy(call.peer, peer, sizeof call.peer);
    call.service = 1; // SPP, 128-bit service class without an SDP name filter
    call.name[0] = 0;
    call.length = sizeof phone_iap;
    memcpy(call.uuid, phone_iap, sizeof phone_iap);
    if (api.DgOpen(&call)) return false;
    struct pollfd p[] = {{events[0], POLLIN, 0}, {fd, POLLIN, 0}};
    Event e;
    if (poll(p, 2, 45000) <= 0 || lost || p[1].revents ||
        read(events[0], &e, sizeof e) != sizeof e || e.kind != OPENED ||
        e.link.status || e.link.service != call.service || dg_closed ||
        e.link.channel < 11 || e.link.channel > 30 || memcmp(peer, e.link.peer, 6)) return false;
    *result = e.link;
    return true;
}

// At most one pending vendor buffer and one local fragment. Read again only
// after the previous fragment is delivered. Callbacks never block on iAP2.
static bool relay(int fd, uint8_t ch) {
    uint8_t rx[1024], tx[1024];
    size_t begin = 0, end = 0;
    bool reading = false, writable = true, ok = false;
    Buffer *pending = NULL;
    long long blocked = 0;
    if (!api.UIPC_Ioctl(ch, WANT_RX, NULL) || send(fd, "R", 1, MSG_NOSIGNAL) != 1) return false;
    while (!lost) {
        // Bound a stuck vendor call without imposing a total session limit.
        alarm(15);
        if (reading && begin == end) {
            uint16_t type = 0;
            begin = 0;
            end = api.UIPC_Read(ch, &type, rx, sizeof rx);
            if (lost || end > sizeof rx) break;
            if (!end) {
                reading = false;
                if (!api.UIPC_Ioctl(ch, WANT_RX, NULL)) break;
            }
        }
        struct pollfd p[] = {{events[0], POLLIN, 0},
            {fd, POLLRDHUP | (pending ? 0 : POLLIN) | (begin != end ? POLLOUT : 0), 0}};
        int n = poll(p, 2, 500);
        if ((n < 0 && errno != EINTR) || lost || (blocked && clock_ms() - blocked > 4000)) break;
        if (n <= 0) continue;
        if (p[1].revents & (POLLHUP | POLLRDHUP | POLLERR | POLLNVAL)) { ok = true; break; }
        if (p[0].revents) {
            Event e;
            if (read(events[0], &e, sizeof e) != sizeof e || e.kind == CLOSED ||
                e.kind == OPENED || e.link.channel != ch) break;
            if (e.kind == IPC_CLOSE) { ok = true; break; }
            if (e.kind == IPC_RX) reading = true;
            if (e.kind == IPC_TX) writable = true;
        }
        if (p[1].revents & POLLOUT) {
            ssize_t sent = send(fd, rx + begin, end - begin, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (sent <= 0) break;
            begin += (size_t)sent;
        }
        if (!pending && (p[1].revents & POLLIN)) {
            ssize_t len = recv(fd, tx, sizeof tx, MSG_DONTWAIT);
            if (len <= 0) { ok = !len; break; }
            pending = api.GKI_getbuf(sizeof(Buffer) + len);
            if (!pending) break;
            *pending = (Buffer){.length=(uint16_t)len};
            memcpy(pending+1, tx, len);
        }
        if (pending && writable && !lost && !dg_closed && !ipc_closed) {
            if (api.UIPC_SendBuf(ch, pending)) {
                pending = NULL; // the library now owns it
                blocked = 0;
            } else {
                writable = false;
                if (!blocked) blocked = clock_ms();
                if (lost || pending->channel || !api.UIPC_Ioctl(ch, WANT_TX, NULL)) break;
            }
        }
    }
    if (pending) api.GKI_freebuf(pending);
    return ok;
}

static bool session(int fd, const uint8_t peer[6]) {
    Manager m = {0};
    Gateway dg = {0};
    Opened link = {0};
    if (pipe2(events, O_CLOEXEC | O_NONBLOCK) || api.MgtOpenInit(&m)) return false;
    strcpy(m.directory, "/var/run/bsa_server/");
    m.callback = management;
    if (api.MgtOpen(&m)) return false;
    bool enabled = false, connected = false, opened = false, ok = false;
    if (!lost && !api.DgEnableInit(&dg)) {
        dg.callback = gateway;
        enabled = !api.DgEnable(&dg);
    }
    if (enabled && !lost) connected = dial(fd, peer, &link);
    if (connected && !lost) opened = api.UIPC_Open(link.channel, ready);
    if (opened && !lost) ok = relay(fd, link.channel);
    // A remote close already retired its handle inside the library.
    if (opened && !lost && !ipc_closed) api.UIPC_Close(link.channel);
    uint16_t handle = 0;
    if (connected && !lost && !dg_closed && !api.DgCloseInit(&handle)) {
        handle = link.handle;
        api.DgClose(&handle);
    }
    uint8_t disable = 0;
    if (enabled && !lost && !api.DgDisableInit(&disable)) api.DgDisable(&disable);
    uint32_t close = 0;
    if (!lost && !api.MgtCloseInit(&close)) api.MgtClose(&close);
    return ok;
}

int atom_bsa_worker(int fd) {
    signal(SIGPIPE, SIG_IGN);
    alarm(100); // last resort for a wedged synchronous vendor call
    uint8_t peer[6];
    if (recv(fd, peer, sizeof peer, MSG_WAITALL) != sizeof peer ||
        !atom_bsa_load()) return 2;
    return session(fd, peer) ? 0 : 1;
}
