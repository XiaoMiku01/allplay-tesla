// One short inbound TCP test from a phone associated with the car's AP.
// Does not start CarPlay or handle any user data beyond recognizing GET.
#define _POSIX_C_SOURCE 200809L
#include "hotspot.h"
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static long long millis(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
    if (geteuid() == 0) {
        fputs("Run as the application user\n", stderr);
        return 2;
    }
    // The receiver uses TCP 7000. In that mode only answer the selected phone.
    struct in_addr phone = {0};
    if (argc != 1 && (argc != 3 || strcmp(argv[1], "--iphone") != 0 ||
                      inet_pton(AF_INET, argv[2], &phone) != 1)) {
        fputs("Usage: test-allplay-hotspot [--iphone IPv4]\n", stderr);
        return 2;
    }
    Hotspot ap;
    struct sockaddr_in local = {.sin_family = AF_INET};
    if (!hotspot_read(HOTSPOT_PATH, &ap) || if_nametoindex(ap.ifname) != ap.index ||
        inet_pton(AF_INET, ap.ip, &local.sin_addr) != 1) {
        fputs("No active AllPlay hotspot\n", stderr);
        return 2;
    }
    if (argc == 3) {
        if (!hotspot_contains(&ap, argv[2])) {
            fputs("Expected a phone on the local hotspot\n", stderr);
            return 2;
        }
        local.sin_port = htons(7000);
    }

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    socklen_t len = sizeof(local);
    if (fd < 0 || bind(fd, (struct sockaddr *)&local, len) || listen(fd, 2) ||
        getsockname(fd, (struct sockaddr *)&local, &len)) {
        perror("hotspot listener");
        return 2;
    }
    const long long end = millis() + 120000;
    printf("%s ready for 120s http://%s:%u/\n", ap.ifname, ap.ip,
           (unsigned)ntohs(local.sin_port));
    fflush(stdout);
    while (1) {
        const long long remaining = end - millis();
        if (remaining <= 0) break;
        struct pollfd wait = {fd, POLLIN, 0};
        int ready = poll(&wait, 1, (int)remaining);
        if (ready < 0 && errno == EINTR) continue;
        if (!ready) break;
        if (ready < 0 || !(wait.revents & POLLIN)) {
            fputs("Listener unavailable\n", stderr);
            return 2;
        }
        struct sockaddr_in peer = {0};
        len = sizeof(peer);
        int client = accept(fd, (struct sockaddr *)&peer, &len);
        if (client < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (client < 0) { perror("accept"); return 2; }
        Hotspot current;
        if (!hotspot_read(HOTSPOT_PATH, &current) || !hotspot_equal(&ap, &current) ||
            if_nametoindex(ap.ifname) != ap.index) {
            close(client);
            fputs("Hotspot changed during test\n", stderr);
            return 2;
        }
        if ((argc == 3 && peer.sin_addr.s_addr != phone.s_addr) ||
            !hotspot_contains(&ap, inet_ntoa(peer.sin_addr))) {
            close(client);
            continue;
        }
        puts("hotspot inbound TCP connected");
        fflush(stdout);
        struct pollfd request = {client, POLLIN, 0};
        char buf[2048];
        if (poll(&request, 1, 1500) > 0 &&
            recv(client, buf, sizeof(buf), MSG_DONTWAIT) >= 4 && !memcmp(buf, "GET ", 4)) {
            static const char response[] =
                "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                "Cache-Control: no-store\r\nConnection: close\r\n\r\nAllPlay Wi-Fi test OK\n";
            const ssize_t n = send(client, response, sizeof(response)-1, MSG_NOSIGNAL | MSG_DONTWAIT);
            close(client);
            close(fd);
            if (n != (ssize_t)(sizeof(response)-1)) return 3;
            puts("response sent, verify on phone");
            return 0;
        }
        close(client);
    }
    close(fd);
    puts("test window closed without HTTP GET");
    return 1;
}
