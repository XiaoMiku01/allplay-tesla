// Follow the firmware's per-interface filter chains. Never substitute a
// global INPUT/OUTPUT rule when the firmware has no dedicated hotspot chain.
#define _GNU_SOURCE
#include "rootd_firewall.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef ROOTD_FIREWALL_TEST
extern int firewall_exec(const char *const args[], char *output, size_t cap);
#else
static int firewall_exec(const char *const args[], char *output, size_t cap) {
    // No shell expansion. Bound the xtables lock wait and discard diagnostics.
    const char *argv[32] = {"/usr/sbin/iptables", "--wait", "1"};
    for (size_t i = 0; args[i]; ++i) {
        if (i + 4 >= sizeof argv / sizeof *argv) return -1;
        argv[3 + i] = args[i];
    }
    int fds[2];
    if (pipe2(fds, O_CLOEXEC)) return -1;
    pid_t pid = fork();
    if (!pid) {
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd < 0 || dup2(nullfd, STDIN_FILENO) < 0 || dup2(nullfd, STDERR_FILENO) < 0 ||
            dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(fds[1]);
    size_t used = 0;
    bool ok = pid > 0;
    while (ok && output) {
        ssize_t n = read(fds[0], output + used, cap - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = !n; break; }
        used += (size_t)n;
        if (used == cap) ok = false; // Reject truncated listings.
    }
    close(fds[0]);
    if (pid < 0) return -1;
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    if (!ok || !WIFEXITED(status)) return -1;
    if (output) output[used] = 0;
    return WEXITSTATUS(status);
}
#endif

typedef struct {
    Hotspot link;
    uid_t uid;
    char chain[2][32];
    unsigned before[2], owned;
} Policy;

static Policy active;
static long long recheck;

static bool discover(Policy *p, unsigned direction) {
    const char *base = direction ? "OUTPUT" : "INPUT";
    char *chain = p->chain[direction];
    char rules[65536], jump[64], target[32], extra;
    if (firewall_exec((const char *[]){"-S", base, NULL}, rules, sizeof rules)) return false;
    snprintf(jump, sizeof jump, "-A %s %s %s -j ", base, direction ? "-o" : "-i", p->link.ifname);
    char *save;
    for (char *line = strtok_r(rules, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, jump, strlen(jump))) continue;
        if (chain[0] || sscanf(line + strlen(jump), "%31[a-zA-Z0-9_.-] %c", target, &extra) != 1 ||
            target[0] == '-' || !strcmp(target, "INPUT") || !strcmp(target, "OUTPUT") ||
            !strcmp(target, "FORWARD")) return false;
        strcpy(chain, target);
    }
    if (!chain[0] || firewall_exec((const char *[]){"-S", chain, NULL}, rules, sizeof rules)) return false;
    char declaration[40], prefix[40];
    snprintf(declaration, sizeof declaration, "-N %s", chain);
    snprintf(prefix, sizeof prefix, "-A %s ", chain);
    // Insert immediately before the unconditional terminal denial. Earlier
    // policy (including the vehicle's own subnet exclusions) stays in effect.
    bool declared = false;
    unsigned pos = 0;
    for (char *line = strtok_r(rules, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!strcmp(line, declaration)) { declared = true; continue; }
        if (strncmp(line, prefix, strlen(prefix))) continue;
        if (p->before[direction]) return false; // Denial was not terminal.
        ++pos;
        const char *rule = line + strlen(prefix);
        if (!strcmp(rule, "-j DROP") || !strcmp(rule, "-j REJECT") ||
            !strncmp(rule, "-j REJECT --reject-with ", sizeof "-j REJECT --reject-with " - 1)) {
            p->before[direction] = pos;
        }
    }
    return declared && p->before[direction] != 0;
}

enum { TCP_IN, UDP_IN, LOCAL_OUT, SSDP_IN, SSDP_OUT, RULE_COUNT };

static int rule(const Policy *p, unsigned part, const char *op) {
    bool out = part == LOCAL_OUT || part == SSDP_OUT;
    bool ssdp = part == SSDP_IN || part == SSDP_OUT;
    char uid[24], net[19], pos[16];
    if (!hotspot_network(&p->link, net)) return -1;
    snprintf(pos, sizeof pos, "%u", p->before[out]);
    snprintf(uid, sizeof uid, "%u", (unsigned)p->uid);
    const char *args[26] = {op, p->chain[out]};
    unsigned n = 2;
    if (!strcmp(op, "-I")) args[n++] = pos;
    args[n++] = out ? "-o" : "-i"; args[n++] = p->link.ifname;
    args[n++] = "-s"; args[n++] = out ? p->link.ip : net;
    args[n++] = "-d"; args[n++] = ssdp ? "239.255.255.250" : (out ? net : p->link.ip);
    if (out) {
        args[n++] = "-m"; args[n++] = "owner";
        args[n++] = "--uid-owner"; args[n++] = uid;
    }
    if (ssdp) {
        args[n++] = "-p"; args[n++] = "udp";
        if (out) { args[n++] = "--sport"; args[n++] = "1900"; }
        args[n++] = "--dport"; args[n++] = "1900";
    } else if (!out) {
        // AirPlay negotiates additional media ports per session.
        args[n++] = "-p"; args[n++] = part ? "udp" : "tcp";
    }
    args[n++] = "-j"; args[n++] = "ACCEPT";
    return firewall_exec(args, NULL, 0);
}

static bool withdraw(void) {
    for (unsigned i = 0; i < RULE_COUNT; ++i) {
        if (!(active.owned & (1u << i))) continue;
        if (!rule(&active, i, "-D") || rule(&active, i, "-C") == 1)
            active.owned &= ~(1u << i);
    }
    recheck = 0;
    if (active.owned) return false;
    active = (Policy){0};
    return true;
}

bool rootd_firewall_sync(const Hotspot *link, uid_t uid, long long now_ms) {
    if (!link) return withdraw();
    if (!hotspot_valid(link) || !uid || uid == (uid_t)-1) {
        withdraw();
        return false;
    }
    bool same = hotspot_equal(link, &active.link) && uid == active.uid;
    if (!same && !withdraw()) return false;
    if (same && now_ms < recheck) return true;
    Policy next = {.link = *link, .uid = uid};
    if (!discover(&next, 0) || !discover(&next, 1) || !strcmp(next.chain[0], next.chain[1])) {
        withdraw();
        return false;
    }
    if (same && (!strcmp(active.chain[0], next.chain[0]) && !strcmp(active.chain[1], next.chain[1])))
        next.owned = active.owned;
    else if (same && !withdraw()) return false;
    active = next;
    for (unsigned i = 0; i < RULE_COUNT; ++i) {
        int exists = rule(&active, i, "-C");
        if (!exists) continue;
        if (exists != 1 || rule(&active, i, "-I")) {
            // Optional discovery must not tear down a working CarPlay link.
            if (i >= SSDP_IN) {
                recheck = now_ms + 5000;
                return true;
            }
            withdraw(); // Roll back only our own partial installation.
            return false;
        }
        active.owned |= 1u << i;
    }
    recheck = now_ms + 30000;
    return true;
}
