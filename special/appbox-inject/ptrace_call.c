// Development helper: call dlopen(path, RTLD_NOW|RTLD_GLOBAL) in a running
// process via ptrace, then call an exported function from that library.
// Usage: ptrace_call PID DLOPEN_FILE_OFF SETPATH SYMBOL_OFF
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static void die(const char *m) { perror(m); exit(1); }

static void mem_write(pid_t tid, unsigned long addr, const void *buf, size_t len) {
    const unsigned char *p = buf;
    while (len) {
        unsigned long a = addr & ~7UL;
        size_t off = addr - a;
        errno = 0;
        long w = ptrace(PTRACE_PEEKDATA, tid, (void *)a, 0);
        if (w == -1 && errno) die("PEEKDATA");
        unsigned char *wp = (unsigned char *)&w;
        size_t n = 8 - off; if (n > len) n = len;
        memcpy(wp + off, p, n);
        if (ptrace(PTRACE_POKEDATA, tid, (void *)a, (void *)w) < 0) die("POKEDATA");
        addr += n; p += n; len -= n;
    }
}

static unsigned long find_lib_base(pid_t pid, const char *needle) {
    char p[64]; snprintf(p, sizeof p, "/proc/%d/maps", pid);
    FILE *f = fopen(p, "r"); if (!f) die("maps");
    char line[1024]; unsigned long base = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long s, e, off; char perms[8], dev[32], name[512];
        int n = sscanf(line, "%lx-%lx %7s %lx %31s %*s %511[^\n]", &s, &e, perms, &off, dev, name);
        if (n >= 6 && strstr(name, needle) && off == 0) { base = s; break; }
    }
    fclose(f);
    return base;
}


static void describe(pid_t tid, unsigned long addr) {
    char mp[64]; snprintf(mp, sizeof mp, "/proc/%d/maps", tid);
    FILE *f = fopen(mp, "r"); char ln[1024];
    while (f && fgets(ln, sizeof ln, f)) {
        unsigned long a, b; char perms[8], dev[32], name[512] = "";
        if (sscanf(ln, "%lx-%lx %7s %*s %31s %*s %511[^\n]", &a, &b, perms, dev, name) >= 4) {
            if (addr >= a && addr < b) {
                fprintf(stderr, "  addr %lx in %s+0x%lx (%s)\n", addr, name, addr - a, perms);
                fclose(f); return;
            }
        }
    }
    if (f) fclose(f);
    fprintf(stderr, "  addr %lx unmapped\n", addr);
}

static unsigned long save_word = 0; static unsigned long bp_addr = 0;

static void install_bp(pid_t tid, unsigned long addr) {
    errno = 0; long w = ptrace(PTRACE_PEEKTEXT, tid, (void *)addr, 0);
    if (w == -1 && errno) die("PEEKTEXT");
    save_word = (unsigned long)w;
    long nw = (w & ~0xffL) | 0xccL;
    if (ptrace(PTRACE_POKETEXT, tid, (void *)addr, (void *)nw) < 0) die("POKETEXT");
    bp_addr = addr;
}
static void remove_bp(pid_t tid) {
    if (bp_addr && ptrace(PTRACE_POKETEXT, tid, (void *)bp_addr, (void *)save_word) < 0) die("POKETEXT restore");
    bp_addr = 0;
}

// Wait until SIGTRAP from our breakpoint. Suppress any other signal and wait again.
static void wait_trap(pid_t tid) {
    int st;
    for (;;) {
        if (waitpid(tid, &st, __WALL) < 0) die("waitpid");
        if (WIFSTOPPED(st)) {
            int sig = WSTOPSIG(st);
            struct user_regs_struct rr;
            if (ptrace(PTRACE_GETREGS, tid, 0, &rr) == 0)
                fprintf(stderr, "stop sig=%d (trap=%d) rip=%llx rsp=%llx rax=%llx\n",
                        sig, SIGTRAP, (unsigned long long)rr.rip,
                        (unsigned long long)rr.rsp, (unsigned long long)rr.rax);
            describe(tid, rr.rip);
            if (sig == SIGTRAP) return;
            fprintf(stderr, "got signal %d, continuing\n", sig);
            if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL) {
                fprintf(stderr, "fatal signal; not continuing\n");
                ptrace(PTRACE_DETACH, tid, 0, 0);
                exit(1);
            }
            if (ptrace(PTRACE_CONT, tid, 0, sig == SIGSTOP ? 0 : sig) < 0) die("CONT");
        } else { fprintf(stderr, "child status 0x%x\n", st); exit(1); }
    }
}

static unsigned long remote_call(pid_t tid, const struct user_regs_struct *save,
                                 unsigned long fn, unsigned long a1, unsigned long a2,
                                 unsigned long a3, unsigned long scratch, unsigned long straddr) {
    struct user_regs_struct r = *save;
    // Write return address at scratch; Python? use mem_write below needs tid.
    unsigned long ret = save->rip;
    mem_write(tid, scratch, &ret, 8);
    r.rip = fn; r.rdi = a1; r.rsi = a2; r.rdx = a3;
    r.rsp = scratch; r.rax = 0; r.orig_rax = (unsigned long)-1;
    install_bp(tid, save->rip);
    if (ptrace(PTRACE_SETREGS, tid, 0, &r) < 0) die("SETREGS");
    if (ptrace(PTRACE_CONT, tid, 0, 0) < 0) die("CONT");
    wait_trap(tid);
    struct user_regs_struct out;
    if (ptrace(PTRACE_GETREGS, tid, 0, &out) < 0) die("GETREGS");
    remove_bp(tid);
    return out.rax;
}

int main(int argc, char **argv) {
    if (argc < 5 || argc > 7) { fprintf(stderr, "usage: %s PID DLOPEN_OFF PATH SYMOFF [DLERROR_OFF]\n", argv[0]); return 2; }
    pid_t tid = (pid_t)atoi(argv[1]);
    unsigned long dlopen_off = strtoul(argv[2], 0, 0);
    const char *path = argv[3];
    unsigned long symoff = strtoul(argv[4], 0, 0);

    setvbuf(stdout, NULL, _IONBF, 0);
    if (ptrace(PTRACE_ATTACH, tid, 0, 0) < 0) die("PTRACE_ATTACH");
    int st; if (waitpid(tid, &st, 0) < 0) die("waitpid attach");
    struct user_regs_struct save;
    if (ptrace(PTRACE_GETREGS, tid, 0, &save) < 0) die("GETREGS");

    unsigned long libc_base = find_lib_base(tid, "/libc.so.6");
    if (!libc_base) { fprintf(stderr, "no libc base\n"); ptrace(PTRACE_DETACH,tid,0,0); return 1; }
    unsigned long dlopen_addr = libc_base + dlopen_off;
    printf("attached pid=%d rip=%llx rsp=%llx libc=%lx dlopen=%lx\n", tid,
           (unsigned long long)save.rip, (unsigned long long)save.rsp, libc_base, dlopen_addr);

    unsigned long sstart = 0, send = 0;
    {
        char mp[64]; snprintf(mp, sizeof mp, "/proc/%d/maps", tid);
        FILE *mf = fopen(mp, "r"); char ln[1024];
        while (mf && fgets(ln, sizeof ln, mf)) {
            if (strstr(ln, "[stack]")) { sscanf(ln, "%lx-%lx", &sstart, &send); break; }
        }
        if (mf) fclose(mf);
    }
    fprintf(stderr, "stack=%lx-%lx rsp=%llx\n", sstart, send, (unsigned long long)save.rsp);
    unsigned long scratch16 = (save.rsp - 0x2000) & ~0xfUL;
    if (!sstart || scratch16 < sstart + 0x100) scratch16 = (sstart + 0x100 + 0xf) & ~0xfUL;
    /* Function entry with a preceding call has rsp%16==8. */
    unsigned long scratch = scratch16 - 8;
    unsigned long straddr = scratch + 0x408;
    fprintf(stderr, "scratch=%lx straddr=%lx\n", scratch, straddr);
    mem_write(tid, straddr, path, strlen(path) + 1);

    unsigned long handle = remote_call(tid, &save, dlopen_addr, straddr, 0x102, 0, scratch, straddr);
    printf("dlopen -> %lx (errno-ish)\n", handle);
    if (!handle) {
        unsigned long dlerror_off = argc > 5 ? strtoul(argv[5], 0, 0) : 0;
        if (dlerror_off) {
            unsigned long mp = remote_call(tid, &save, libc_base + dlerror_off, 0, 0, 0, scratch, straddr);
            printf("dlerror string at %lx: ", mp);
            if (mp) { char mb[512]; size_t i = 0; for (; i < sizeof mb - 1; i++) { errno = 0; long w = ptrace(PTRACE_PEEKDATA, tid, (void *)(mp + i), 0); if (w == -1 && errno) break; ((char*)mb)[i] = (char)(w & 0xff); if (((char*)mb)[i] == 0) break; } mb[i] = 0; printf("%s\n", mb); }
            else printf("(null)\n");
        }
        ptrace(PTRACE_SETREGS, tid, 0, &save);
        ptrace(PTRACE_DETACH, tid, 0, 0); return 1;
    }

    unsigned long base = find_lib_base(tid, argc > 6 ? argv[6] : "allplay_now_v2.so");
    printf("library base=%lx\n", base);
    if (!base) { ptrace(PTRACE_DETACH, tid, 0, 0); return 1; }
    unsigned long fn = base + symoff;
    unsigned long ret = remote_call(tid, &save, fn, 0, 0, 0, scratch, straddr);
    printf("allplay_register_now() -> %lu\n", ret);

    if (ptrace(PTRACE_SETREGS, tid, 0, &save) < 0) die("SETREGS restore");
    if (ptrace(PTRACE_DETACH, tid, 0, 0) < 0) die("DETACH");
    printf("detached\n");
    return 0;
}
