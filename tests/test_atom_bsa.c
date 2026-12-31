// Exercise the call boundary without loading a Bluetooth library or using a radio.
#include "atom/bsa.c"
#include <assert.h>
#include <stdlib.h>
#include <sys/wait.h>

static const uint8_t phone[6] = {1,2,3,4,5,6};
static Callback mgt, dg;
static void (*ipc)(Buffer *);
static enum { TRANSFER, BAD_CHANNEL, WRONG_PEER, DISCONNECTED, CANCEL } mode;
static int sent, armed, received, closed;
static Buffer *retry;

#define INIT(name, type) static uint16_t name##Init(type *v) { memset(v, 0, sizeof *v); return 0; }
CALLS(INIT)
#undef INIT
static uint16_t MgtOpen(Manager *m) {
    assert(!strcmp(m->directory, "/var/run/bsa_server/"));
    mgt = m->callback;
    return 0;
}
static uint16_t DgEnable(Gateway *g) { dg = g->callback; return 0; }
static uint16_t DgOpen(Dial *d) {
    static const uint8_t uuid[] = {0,0,0,0,0xde,0xca,0xfa,0xde,0xde,0xca,0xde,0xaf,0xde,0xca,0xca,0xfe};
    assert(d->length == 16 && !memcmp(d->uuid, uuid, 16));
    assert(d->service == 1 && !d->name[0] && !memcmp(d->peer, phone, 6));
    Opened event = {.handle=123, .service=1, .channel=mode == BAD_CHANNEL ? 255 : 11};
    if (mode != WRONG_PEER) memcpy(event.peer, phone, 6);
    if (mode == DISCONNECTED) mgt(0, NULL);
    else if (mode != CANCEL) dg(OPENED, &event);
    return 0;
}
static uint16_t DgClose(uint16_t *h) { assert(*h == 123); closed |= 2; return 0; }
static uint16_t DgDisable(uint8_t *p) { (void)p; closed |= 4; return 0; }
static uint16_t MgtClose(uint32_t *p) { (void)p; closed |= 8; return 0; }

static void event(int kind) {
    Buffer *msg = calloc(1, sizeof *msg);
    msg->event = kind;
    msg->channel = 11;
    ipc(msg);
}
static uint8_t UIPC_Open(uint8_t ch, void (*cb)(Buffer *)) { assert(ch == 11); ipc = cb; return 1; }
static void UIPC_Close(uint8_t ch) { assert(ch == 11); closed |= 1; }
static uint8_t UIPC_Ioctl(uint8_t ch, int op, void *p) {
    assert(ch == 11 && !p);
    if (op == WANT_TX) event(IPC_TX);
    else {
        assert(op == WANT_RX);
        if (!armed++) event(IPC_RX);
    }
    return 1;
}
static uint32_t UIPC_Read(uint8_t ch, uint16_t *type, uint8_t *data, uint16_t size) {
    assert(ch == 11 && type && size >= 2);
    if (received++) return 0;
    memcpy(data, "in", 2);
    return 2;
}
static void *GKI_getbuf(uint16_t n) { return malloc(n); }
static void GKI_freebuf(void *p) { free(p); }
static uint8_t UIPC_SendBuf(uint8_t ch, Buffer *msg) {
    assert(ch == 11 && msg->length == 3 && !memcmp(msg+1, "out", 3));
    if (!sent++) { retry = msg; return 0; }
    assert(msg == retry);
    free(msg);
    event(IPC_CLOSE);
    return 1;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--firmware")) return !atom_bsa_load();
    assert(!build_id("/dev/null", ""));
#define SET(name, type) api.name##Init = name##Init; api.name = name;
    CALLS(SET)
#undef SET
#define SET(type, name, args) api.name = name;
    STREAM(SET)
#undef SET
    for (mode = TRANSFER; mode <= CANCEL; ++mode) {
        int fds[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            alarm(4);
            close(fds[0]);
            assert(session(fds[1], phone) == (mode == TRANSFER));
            assert(closed == (mode == TRANSFER ? 14 : mode == DISCONNECTED ? 0 : 12));
            if (mode == TRANSFER) assert(sent == 2 && armed == 2);
            _exit(0);
        }
        close(fds[1]);
        if (mode == TRANSFER) {
            char data[3];
            assert(recv(fds[0], data, 3, MSG_WAITALL) == 3 && !memcmp(data, "Rin", 3));
            assert(write(fds[0], "out", 3) == 3);
        }
        if (mode != CANCEL) {
            char extra;
            assert(!read(fds[0], &extra, 1));
        }
        close(fds[0]);
        int status;
        assert(waitpid(child, &status, 0) == child && status == 0);
    }
}
