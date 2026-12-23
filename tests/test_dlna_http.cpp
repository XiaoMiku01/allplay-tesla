// Loopback-only controller and event endpoint. Uses distinct addresses
// for the receiver, its paired phone, and an unrelated client.
#include "dlna_http.h"
#include "dlna_renderer.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr char local[] = "127.0.0.1";
constexpr char phone[] = "127.0.0.2";
constexpr char uuid[] = "a14b1354-0780-4aa6-a87d-f2671605117f";

struct Video final : allplay::ParkVideo {
    bool permitted = true;
    int loads = 0;
    allplay::ParkState current;
    bool allowed() const override { return permitted; }
    void permitUntil(uint64_t) override {}
    bool load(const std::string& url, double) override {
        assert(permitted && url == "https://media.example.org/movie.mp4?a=1&b=2");
        ++loads;
        current.active = true;
        return true;
    }
    void show() override {}
    void play(bool value) override { current.playing = current.playWhenReady = value; }
    void seek(double) override {}
    void stop() override { current = {}; }
    allplay::ParkState state() const override { return current; }
};

sockaddr_in address(const char* ip, uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    assert(inet_pton(AF_INET, ip, &addr.sin_addr) == 1);
    addr.sin_port = htons(port);
    return addr;
}

struct Socket {
    int fd;
    explicit Socket(int value) : fd(value) { assert(fd >= 0); }
    explicit Socket(const char* ip) : Socket(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        auto addr = address(ip, 0);
        assert(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    }
    ~Socket() { close(fd); }
    void connectTo(uint16_t port) {
        auto dest = address(local, port);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&dest), sizeof dest) == 0);
    }
    void write(const std::string& text) {
        assert(send(fd, text.data(), text.size(), MSG_NOSIGNAL) == ssize_t(text.size()));
    }
    std::string read(allplay::DlnaHttp& server, bool waitClose = true) {
        std::string response;
        const auto until = Clock::now() + 2s;
        while (Clock::now() < until) {
            server.poll();
            char data[8192];
            auto n = recv(fd, data, sizeof data, MSG_DONTWAIT);
            if (!n || (n < 0 && errno == ECONNRESET)) return response;
            if (n > 0) {
                response.append(data, size_t(n));
                if (!waitClose && response.find("\r\n\r\n") != response.npos) return response;
            } else assert(errno == EAGAIN || errno == EWOULDBLOCK);
            std::this_thread::sleep_for(1ms);
        }
        assert(false);
        return {};
    }
};

std::string request(allplay::DlnaHttp& server, const std::string& command, int code) {
    Socket client(phone);
    client.connectTo(server.port());
    client.write(command);
    auto result = client.read(server);
    if (result.find("HTTP/1.1 " + std::to_string(code) + " ") != 0) {
        std::fprintf(stderr, "expected status %d, got %.12s\n", code, result.c_str());
        assert(false);
    }
    return result;
}

std::string header(const std::string& response, const std::string& key) {
    const auto marker = "\r\n" + key + ": ";
    auto p = response.find(marker);
    assert(p != response.npos);
    p += marker.size();
    return response.substr(p, response.find("\r\n", p) - p);
}

std::pair<std::string, std::string> soap(const std::string& service, const std::string& action,
                                         const std::string& args = {}) {
    const auto urn = "urn:schemas-upnp-org:service:" + service + ":1";
    auto body = "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
                "<s:Body><u:" + action + " xmlns:u=\"" + urn + "\"><InstanceID>0</InstanceID>" +
                args + "</u:" + action + "></s:Body></s:Envelope>";
    auto head = "POST /dlna/" + service + "/control HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                "Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + urn + "#" + action +
                "\"\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    return {head, body};
}

void controls(allplay::DlnaHttp& server) {
    const std::string description = "GET /description.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    Socket slow(phone);
    slow.connectTo(server.port());
    slow.write("POST /dlna/");
    Socket other("127.0.0.3");
    other.connectTo(server.port());
    other.write(description);
    assert(other.read(server).empty());
    auto xml = request(server, description, 200);
    assert(xml.find("MediaRenderer") != xml.npos && xml.find(uuid) != xml.npos);
    assert(header(xml, "SERVER") == "POSIX/1.0 UPnP/1.0 AllPlay/1.0");
    auto head = request(server, "HEAD /description.xml HTTP/1.0\r\n\r\n", 200);
    assert(header(head, "Content-Length") == header(xml, "Content-Length"));
    assert(head.find("\r\n\r\n") + 4 == head.size());
    request(server, "GET /missing HTTP/1.0\r\n\r\n", 404);
    request(server, "GET /dlna/AVTransport.xml HTTP/1.0\r\n\r\n", 200);
    request(server, "POST /x HTTP/1.1\r\n\r\n", 411);
    request(server, "POST /x HTTP/1.1\r\nContent-Length: 300000\r\n\r\n", 413);
    request(server, "POST /x HTTP/1.1\r\nContent-Length: 1\r\ncontent-length: 1\r\n\r\nx", 400);
    request(server, "POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", 501);
    request(server, "GET /description.xml HTTP/1.1\r\n\r\nextra", 400);
    auto [headers, body] = soap("AVTransport", "GetTransportInfo");
    Socket client(phone);
    client.connectTo(server.port());
    client.write(headers + "Expect: 100-continue\r\n\r\n");
    assert(client.read(server, false) == "HTTP/1.1 100 Continue\r\n\r\n");
    client.write(body.substr(0, 16));
    server.poll();
    client.write(body.substr(16));
    auto reply = client.read(server);
    assert(reply.find("HTTP/1.1 200 OK") == 0 && reply.find("GetTransportInfoResponse") != reply.npos);
    auto [bad, wrong] = soap("AVTransport", "UnsupportedAction");
    request(server, bad + "\r\n" + wrong, 500);
}

void playback(allplay::DlnaHttp& server, Video& player) {
    auto sendAction = [&](const std::string& action, const std::string& args, int expected = 200) {
        auto [header, body] = soap("AVTransport", action, args);
        return request(server, header + "\r\n" + body, expected);
    };
    sendAction("SetAVTransportURI", "<CurrentURI>https://media.example.org/movie.mp4?a=1&amp;b=2</CurrentURI>"
                                    "<CurrentURIMetaData/><StartPosition>20</StartPosition><VendorExtra/>");
    assert(!player.loads);
    sendAction("Play", "<Speed>1</Speed>");
    assert(player.loads == 1 && player.current.playing);
    player.permitted = false;
    auto response = sendAction("GetTransportInfo", "");
    assert(!player.current.active && response.find("NO_MEDIA_PRESENT") != response.npos);
    player.permitted = true;
    sendAction("Play", "<Speed>1</Speed>", 500);
    assert(player.loads == 1);
}

void events(allplay::DlnaHttp& server) {
    Socket callback(phone);
    assert(listen(callback.fd, 4) == 0);
    sockaddr_in bound{};
    socklen_t size = sizeof bound;
    assert(getsockname(callback.fd, reinterpret_cast<sockaddr*>(&bound), &size) == 0);
    const auto endpoint = "http://127.0.0.2:" + std::to_string(ntohs(bound.sin_port)) + "/events?test=1";
    const std::string path = " /dlna/RenderingControl/event HTTP/1.1\r\n";
    auto subscribe = [&](const std::string& url) {
        return "SUBSCRIBE" + path + "NT: upnp:event\r\nTimeout: Second-infinite\r\nCALLBACK: <" +
               url + ">\r\n\r\n";
    };
    for (const char* invalid : {"http://127.0.0.1:8080/", "http://127.0.0.3:8080/", "http://phone:8080/",
                                 "https://127.0.0.2:8080/", "http://127.0.0.2:80/", "http://127.0.0.2:65536/",
                                 "http://127.0.0.2:8080@127.0.0.3/", "http://127.0.0.2:8080/><http://127.0.0.3:8080/"})
        request(server, subscribe(invalid), 412);
    auto answer = request(server, subscribe(endpoint), 200);
    auto sid = header(answer, "SID");
    assert(sid.size() == 41 && sid.find("uuid:") == 0);
    assert(header(answer, "TIMEOUT") == "Second-1800");
    auto notification = [&](unsigned seq, bool redirect) {
        const auto until = Clock::now() + 2s;
        int peer = -1;
        while (Clock::now() < until) {
            server.poll();
            pollfd ready{callback.fd, POLLIN, 0};
            if (::poll(&ready, 1, 1) > 0) {
                peer = accept(callback.fd, reinterpret_cast<sockaddr*>(&bound), &size);
                break;
            }
        }
        Socket event(peer);
        assert(bound.sin_addr.s_addr == address(local, 0).sin_addr.s_addr);
        auto data = event.read(server, false);
        assert(data.find("NOTIFY /events?test=1 HTTP/1.1") == 0);
        assert(header(data, "SID") == sid && header(data, "SEQ") == std::to_string(seq));
        assert(header(data, "NTS") == "upnp:propchange");
        assert(data.find("propertyset") != data.npos);
        event.write(redirect ? "HTTP/1.1 302 Found\r\nLocation: " + endpoint + "\r\n\r\n"
                             : "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        assert(event.read(server).empty());
    };
    notification(0, false);
    auto renew = "SUBSCRIBE" + path + "SID: " + sid + "\r\nTimeout: Second-20\r\n\r\n";
    assert(header(request(server, renew, 200), "TIMEOUT") == "Second-20");
    auto [head, body] = soap("RenderingControl", "SetVolume",
                             "<Channel>Master</Channel><DesiredVolume>37</DesiredVolume>");
    request(server, head + "\r\n" + body, 200);
    notification(1, false);
    auto cancel = "UNSUBSCRIBE" + path + "SID: " + sid + "\r\n\r\n";
    request(server, cancel, 200);
    request(server, cancel, 412);
    request(server, renew, 412);
    sid = header(request(server, subscribe(endpoint), 200), "SID");
    notification(0, true);
    request(server, "UNSUBSCRIBE" + path + "SID: " + sid + "\r\n\r\n", 412);
    pollfd ready{callback.fd, POLLIN, 0};
    assert(::poll(&ready, 1, 20) == 0);

    // An unresponsive callback must not prevent a different control
    // connection from progressing. The lease still expires during it.
    auto shortLease = "SUBSCRIBE" + path + "NT: upnp:event\r\nTIMEOUT: Second-1\r\nCALLBACK: <" +
                      endpoint + ">\r\n\r\n";
    sid = header(request(server, shortLease, 200), "SID");
    assert(::poll(&ready, 1, 500) == 1);
    Socket holding(accept(callback.fd, nullptr, nullptr));
    auto pending = holding.read(server, false);
    assert(header(pending, "SID") == sid);
    request(server, "GET /description.xml HTTP/1.0\r\n\r\n", 200);
    std::this_thread::sleep_for(1050ms);
    request(server, "SUBSCRIBE" + path + "SID: " + sid + "\r\n\r\n", 412);
    assert(holding.read(server).empty());
}
} // namespace

int main() {
    Video video;
    allplay::DlnaRenderer renderer(video);
    allplay::DlnaHttp server;
    assert(!server.start("0.0.0.0", phone, uuid, renderer));
    assert(!server.start(local, "239.255.255.250", uuid, renderer));
    assert(!server.start(local, local, uuid, renderer));
    assert(server.start(local, phone, uuid, renderer) && server.port());
    allplay::DlnaHttp second;
    assert(second.start(local, phone, uuid, renderer) && second.port() != server.port());
    second.stop();
    controls(server);
    playback(server, video);
    events(server);
    server.stop();
    server.poll();
    assert(!server.port());
    std::puts("DLNA HTTP, SOAP dispatch, paired-phone events and shutdown passed");
}
