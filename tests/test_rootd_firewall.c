// All operations target the two in-memory chains below. No external commands.
#ifndef ROOTD_FIREWALL_TEST
#error "Compile the firewall with its simulated executor"
#endif
#include "rootd_firewall.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "firewall test failure on line %d: %s\n", __LINE__, #x); \
    exit(1); } } while (0)

typedef struct { char text[320]; } Rule;
typedef struct { const char *name; Rule rules[5]; unsigned count; } Chain;
static Chain input = {.name = "HOT_IN"}, output = {.name = "HOT_OUT"};
static const char *interface = "ap9";
static enum { NORMAL, NO_JUMP, MULTIPLE, CONDITIONAL, NO_DENY, AFTER_DENY, READ_FAILED } scenario;
static unsigned inserted, removed, fail_at, listings;

static void append(char *s, size_t cap, const char *text) {
    CHECK(strlen(s) + strlen(text) < cap);
    strcat(s, text);
}

static int listing(const char *name, char *out, size_t cap) {
    CHECK(out && cap);
    ++listings;
    out[0] = 0;
    if (!strcmp(name, "INPUT") || !strcmp(name, "OUTPUT")) {
        bool in = !strcmp(name, "INPUT");
        char line[128];
        int n = snprintf(line, sizeof line, "-P %s ACCEPT\n-A %s %s %s %s-j %s\n",
                         name, name, in ? "-i" : "-o",
                         in && scenario == NO_JUMP ? "station" : interface,
                         in && scenario == CONDITIONAL ? "-p tcp " : "",
                         in ? input.name : output.name);
        CHECK(n > 0 && (size_t)n < sizeof line);
        append(out, cap, line);
        if (in && scenario == MULTIPLE) append(out, cap, "-A INPUT -i ap9 -j OTHER\n");
        return 0;
    }
    Chain *chain = !strcmp(name, input.name) ? &input : &output;
    CHECK(!strcmp(name, chain->name));
    if (scenario == READ_FAILED) return 2;
    // Preserve the first rule and the terminal policy on each chain.
    append(out, cap, chain == &input ? "-N HOT_IN\n-A HOT_IN -p icmp -j ACCEPT\n"
                                   : "-N HOT_OUT\n-A HOT_OUT -p icmp -j ACCEPT\n");
    for (unsigned i = 0; i < chain->count; ++i) {
        append(out, cap, "-A ");
        append(out, cap, name);
        append(out, cap, chain->rules[i].text);
        append(out, cap, "\n");
    }
    if (scenario != NO_DENY)
        append(out, cap, chain == &input ? "-A HOT_IN -j DROP\n"
                                       : "-A HOT_OUT -j REJECT --reject-with icmp-port-unreachable\n");
    if (scenario == AFTER_DENY && chain == &input) append(out, cap, "-A HOT_IN -j RETURN\n");
    return 0;
}

int firewall_exec(const char *const args[], char *out, size_t cap) {
    CHECK(args[0] && args[1]);
    if (!strcmp(args[0], "-S")) return listing(args[1], out, cap);
    Chain *chain = !strcmp(args[1], input.name) ? &input : &output;
    CHECK(!strcmp(args[1], chain->name));
    bool insert = !strcmp(args[0], "-I");
    Rule r = {0};
    for (unsigned i = insert ? 3 : 2; args[i]; ++i) {
        append(r.text, sizeof r.text, " ");
        append(r.text, sizeof r.text, args[i]);
    }
    unsigned pos = 0;
    while (pos < chain->count && strcmp(chain->rules[pos].text, r.text)) ++pos;
    if (!strcmp(args[0], "-C")) return pos == chain->count;
    if (insert) {
        CHECK(pos == chain->count && chain->count < 5);
        unsigned at = (unsigned)atoi(args[2]);
        CHECK(at >= 2 && at <= chain->count + 2); // after ICMP, before the deny
        if (fail_at && --fail_at == 0) return 2;
        pos = at - 2;
        memmove(chain->rules + pos + 1, chain->rules + pos, (chain->count - pos) * sizeof r);
        chain->rules[pos] = r;
        ++chain->count;
        ++inserted;
        return 0;
    }
    CHECK(!strcmp(args[0], "-D"));
    if (pos == chain->count) return 1;
    --chain->count;
    memmove(chain->rules + pos, chain->rules + pos + 1, (chain->count - pos) * sizeof r);
    ++removed;
    return 0;
}

static bool option(const Rule *rule, const char *flag, const char *value) {
    char expected[80];
    snprintf(expected, sizeof expected, " %s %s", flag, value);
    const char *match = strstr(rule->text, expected);
    if (!match) return false;
    match += strlen(expected);
    if ((!strcmp(flag, "-s") || !strcmp(flag, "-d")) && !strncmp(match, "/32", 3)) match += 3;
    return !*match || *match == ' ';
}

static void check_rules(const Hotspot *ap, const char *subnet, const char *uid) {
    CHECK(input.count == 3 && output.count == 2);
    unsigned tcp = 0, udp = 0, in_ssdp = 0, out_ssdp = 0;
    for (unsigned i = 0; i < input.count; ++i) {
        Rule *r = input.rules + i;
        CHECK(option(r, "-i", ap->ifname) && option(r, "-s", subnet));
        CHECK(option(r, "-j", "ACCEPT") && !strstr(r->text, "--sport"));
        if (option(r, "-d", ap->ip)) {
            tcp += option(r, "-p", "tcp");
            udp += option(r, "-p", "udp");
        } else {
            CHECK(option(r, "-d", "239.255.255.250") && option(r, "-p", "udp"));
            CHECK(option(r, "--dport", "1900"));
            ++in_ssdp;
        }
    }
    for (unsigned i = 0; i < output.count; ++i) {
        Rule *r = output.rules + i;
        CHECK(option(r, "-o", ap->ifname) && option(r, "-s", ap->ip));
        CHECK(option(r, "-m", "owner") && option(r, "--uid-owner", uid) && option(r, "-j", "ACCEPT"));
        if (option(r, "-d", subnet)) continue;
        CHECK(option(r, "-d", "239.255.255.250") && option(r, "-p", "udp"));
        CHECK(option(r, "--sport", "1900") && option(r, "--dport", "1900"));
        ++out_ssdp;
    }
    CHECK(tcp == 1 && udp == 1 && in_ssdp == 1 && out_ssdp == 1);
}

int main(void) {
    const Hotspot first = {"ap9", "192.168.33.17", 27, 15};
    Hotspot next = {"road7", "192.168.33.17", 27, 18};
    long long now = 1000;
    for (scenario = NO_JUMP; scenario <= READ_FAILED; ++scenario) {
        CHECK(!rootd_firewall_sync(&first, 1317, now));
        CHECK(!inserted && !removed);
        now += 31000;
    }
    scenario = NORMAL;
    CHECK(rootd_firewall_sync(&first, 1317, now));
    check_rules(&first, "192.168.33.0/27", "1317");
    Rule prior = input.rules[0];
    unsigned reads = listings;
    rootd_firewall_sync(&first, 1317, now + 1000);
    CHECK(listings == reads && inserted == 5 && !removed);
    // Simulate the network manager rebuilding the chain between polls.
    --input.count;
    now += 31000;
    CHECK(rootd_firewall_sync(&first, 1317, now));
    CHECK(listings > reads);
    check_rules(&first, "192.168.33.0/27", "1317");

    interface = next.ifname;
    CHECK(rootd_firewall_sync(&next, 1317, ++now));
    check_rules(&next, "192.168.33.0/27", "1317");
    strcpy(next.ip, "10.24.9.18");
    next.prefix = 23;
    CHECK(rootd_firewall_sync(&next, 1317, ++now));
    check_rules(&next, "10.24.8.0/23", "1317");
    CHECK(rootd_firewall_sync(&next, 4200, ++now));
    check_rules(&next, "10.24.8.0/23", "4200");
    rootd_firewall_sync(NULL, 4200, ++now);
    CHECK(!input.count && !output.count);

    interface = first.ifname;
    input.rules[input.count++] = prior; // Owned by another component.
    unsigned before = removed;
    CHECK(rootd_firewall_sync(&first, 1317, now += 31000));
    check_rules(&first, "192.168.33.0/27", "1317");
    rootd_firewall_sync(NULL, 1317, ++now);
    CHECK(removed == before + 4 && input.count == 1 && !output.count);
    CHECK(!strcmp(input.rules[0].text, prior.text));

    before = removed;
    fail_at = 2;
    rootd_firewall_sync(&first, 1317, now + 31000);
    CHECK(!fail_at && removed == before + 1 && input.count == 1 && !output.count);
    CHECK(!strcmp(input.rules[0].text, prior.text));
    // Losing multicast support must not cancel a working CarPlay link.
    input.count = 0;
    fail_at = 5;
    CHECK(rootd_firewall_sync(&first, 1317, now += 62000));
    CHECK(!fail_at && input.count == 3 && output.count == 1);
    CHECK(rootd_firewall_sync(&first, 1317, now += 5100));
    check_rules(&first, "192.168.33.0/27", "1317");
    CHECK(rootd_firewall_sync(NULL, 1317, ++now));
    CHECK(!input.count && !output.count);
    puts("PASS simulated hotspot firewall scope, replacement, existing rules and rollback");
}
