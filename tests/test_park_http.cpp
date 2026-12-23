// Decode HLS with real libavformat. All data comes from an in-memory
// app loader or a loopback-only phone fixture.
#include "park_http.h"
#include "park_proxy.h"
#include "park_video.h"
extern "C" {
#include <libavcodec/avcodec.h>
}

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using namespace allplay;
using Bytes = std::vector<uint8_t>;
static int interrupt(void* p) { return *static_cast<bool*>(p); }

static void decode(AVFormatContext* ctx, bool movie, const char* source) {
    assert(avformat_find_stream_info(ctx, nullptr) >= 0);
    const int index = av_find_best_stream(ctx, movie ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO,
                                          -1, -1, nullptr, 0);
    assert(index >= 0);
    const auto* codec = ctx->streams[index]->codecpar;
    assert(codec->codec_id == (movie ? AV_CODEC_ID_H264 : AV_CODEC_ID_AAC));
    auto* packet = av_packet_alloc();
    assert(packet);
    const auto* decoder = avcodec_find_decoder(codec->codec_id);
    auto* dec = avcodec_alloc_context3(decoder);
    assert(decoder && dec && avcodec_parameters_to_context(dec, codec) == 0);
    assert(avcodec_open2(dec, decoder, nullptr) == 0);
    int packets = 0, frames = 0;
    auto* frame = av_frame_alloc();
    assert(frame);
    auto push = [&](AVPacket* data) {
        assert(avcodec_send_packet(dec, data) == 0);
        while (avcodec_receive_frame(dec, frame) == 0) {
            ++frames;
            assert(movie ? frame->width > 0 && frame->height > 0 : frame->nb_samples > 0);
            av_frame_unref(frame);
        }
    };
    while (av_read_frame(ctx, packet) == 0) {
        if (packet->stream_index == index && packet->size) { ++packets; push(packet); }
        av_packet_unref(packet);
    }
    push(nullptr);
    assert(packets > 0 && frames > 0);
    std::fprintf(stderr, "%s HLS packets=%d decoded=%d\n", source, packets, frames);
    av_frame_free(&frame);
    avcodec_free_context(&dec);
    av_packet_free(&packet);
}

static int listener(uint16_t& port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    assert(fd >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    assert(inet_pton(AF_INET, "127.0.0.2", &address.sin_addr) == 1);
    assert(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
    assert(listen(fd, 4) == 0);
    socklen_t len = sizeof address;
    assert(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &len) == 0);
    port = ntohs(address.sin_port);
    return fd;
}

static void phoneHls(const Bytes& segment, const std::string& file, bool movie) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    uint16_t port, other;
    int phone = listener(port), unrelated = listener(other);
    auto origin = "http://127.0.0.2:" + std::to_string(port);
    auto otherOrigin = "http://127.0.0.2:" + std::to_string(other);
    std::atomic<bool> finished{false};
    bool master = false, playlist = false, media = false, redirect = false;
    auto deadline = Clock::now() + 8s;
    auto worker = std::thread([&] {
        while (!finished && Clock::now() < deadline) {
            pollfd sockets[] = {{phone, POLLIN, 0}, {unrelated, POLLIN, 0}};
            if (poll(sockets, 2, 20) <= 0) continue;
            // Redirecting to another service on the same phone is forbidden.
            assert(!sockets[1].revents);
            sockaddr_in source{};
            socklen_t len = sizeof source;
            int client = accept(phone, reinterpret_cast<sockaddr*>(&source), &len);
            assert(client >= 0 && source.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
            timeval timeout{1, 0};
            assert(setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0);
            assert(setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0);
            std::string request;
            while (request.find("\r\n\r\n") == request.npos) {
                char buffer[1024];
                auto n = recv(client, buffer, sizeof buffer, 0);
                assert(n > 0 && request.size() < 8192 && Clock::now() < deadline);
                request.append(buffer, size_t(n));
            }
            assert(request.compare(0, 4, "GET ") == 0);
            auto path = request.substr(4, request.find(' ', 4) - 4);
            std::string status = "200 OK", body;
            if (path == "/catalog/master.m3u8") {
                master = true;
                body = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=950000\nsegments/list.m3u8\n";
            } else if (path == "/catalog/segments/list.m3u8") {
                playlist = true;
                body = "#EXTM3U\n#EXT-X-TARGETDURATION:3\n#EXTINF:2,\n" + file + "\n#EXT-X-ENDLIST\n";
            } else if (path == "/catalog/segments/" + file) {
                media = true;
                body.assign(segment.begin(), segment.end());
            } else if (path == "/redirect.m3u8") {
                redirect = true;
                status = "302 Found\r\nLocation: " + otherOrigin + "/catalog/master.m3u8";
            } else assert(false);
            const std::string response = "HTTP/1.1 " + status + "\r\nConnection: close\r\nContent-Length: " +
                                         std::to_string(body.size()) + "\r\n\r\n" + body;
            size_t offset = 0;
            while (offset < response.size()) {
                auto n = send(client, response.data() + offset, response.size() - offset, MSG_NOSIGNAL);
                assert(n > 0 && Clock::now() < deadline);
                offset += size_t(n);
            }
            close(client);
        }
    });

    // The production factory rejects loopback. Supply just this isolated
    // test with an explicit endpoint and leave production validation intact.
    assert(!parkPhoneMedia(origin + "/catalog/master.m3u8", "127.0.0.2", "127.0.0.1"));
    auto resources = std::make_shared<ParkResources>();
    resources->phoneMedia = std::make_shared<ParkPhoneMedia>(
        ParkPhoneMedia{origin, "127.0.0.2", "127.0.0.1", port});
    auto expired = [](void* value) -> int {
        return Clock::now() >= *static_cast<const Clock::time_point*>(value);
    };
    ParkHttp http({expired, &deadline}, resources);
    AVFormatContext* ctx = nullptr;
    assert(http.open(&ctx, origin + "/catalog/master.m3u8") == 0);
    decode(ctx, movie, "phone");
    http.close(&ctx);
    assert(http.open(&ctx, origin + "/redirect.m3u8") < 0 && !ctx);
    assert(http.open(&ctx, otherOrigin + "/catalog/master.m3u8") < 0 && !ctx);
    finished = true;
    worker.join();
    assert(master && playlist && media && redirect);
    pollfd check{unrelated, POLLIN, 0};
    assert(poll(&check, 1, 0) == 0);
    close(phone);
    close(unrelated);
}

int main(int argc, char** argv) {
    bool cancelled = false;
    auto resources = std::make_shared<ParkResources>();
    Bytes segment;
    const bool movie = argc == 2;
    if (movie) {
        std::ifstream file(argv[1], std::ios::binary);
        assert(file);
        segment.assign(std::istreambuf_iterator<char>(file), {});
    } else {
        // One AAC-LC ADTS stereo silence frame, 48 kHz.
        const Bytes frame{0xff,0xf1,0x4c,0x80,0x01,0xbf,0xfc,0x21,0x10,0x04,0x60,0x8c,0x1c};
        for (int n = 0; n < 96; ++n) segment.insert(segment.end(), frame.begin(), frame.end());
    }
    const std::string file = movie ? "media.ts" : "media.aac";
    const std::string master = "appmedia://catalog/current/master.m3u8";
    const std::string child = "appvideo://movie/segments/list.m3u8";
    const std::string leaf = "appvideo://movie/segments/" + file;
    std::vector<std::string> requests;
    resources->fetch = [&](const std::string& url, ParkResource& response, const ParkResources::Cancel& abort) {
        assert(!abort());
        auto& out = response.bytes;
        requests.push_back(url);
        if (url == "apple://start") { response.redirect = master; return true; }
        if (url == "apple://loop") { response.redirect = url; return true; }
        if (url == "apple://local") { response.redirect = "file:///media"; return true; }
        if (url == leaf) { out = segment; return true; }
        std::string text;
        if (url == master) text = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=950000\n" + child + "\n";
        else if (url == child)
            text = "#EXTM3U\n#EXT-X-TARGETDURATION:3\n#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:2,\n" + file + "\n#EXT-X-ENDLIST\n";
        else if (url == "apple://bad/list.m3u8")
            text = "#EXTM3U\n#EXT-X-KEY:METHOD=AES-128,URI=\"skd://key\"\n";
        else return false;
        out.assign(text.begin(), text.end());
        return true;
    };
    ParkHttp http({interrupt, &cancelled}, resources);
    AVFormatContext* ctx = nullptr;
    assert(http.open(&ctx, "apple://start") == 0);
    decode(ctx, movie, "app");
    http.close(&ctx);
    for (const auto& expected : {master, child, leaf})
        assert(std::find(requests.begin(), requests.end(), expected) != requests.end());
    assert(http.open(&ctx, "apple://loop") < 0 && !ctx);
    assert(http.open(&ctx, "apple://local") < 0 && !ctx);
    size_t count = requests.size();
    for (const auto& unsupported : {"file:///a", "skd://key", "data:,no", "http://127.0.0.1:1234/local",
                                     "https://r0.park.invalid/unknown.m3u8"}) {
        assert(http.open(&ctx, unsupported) < 0 && !ctx);
        assert(requests.size() == count);
    }
    assert(http.open(&ctx, "apple://bad/list.m3u8") < 0 && !ctx);
    assert(requests.size() == count + 1);
    phoneHls(segment, file, movie);
    cancelled = true;
    assert(http.open(&ctx, master) < 0 && requests.size() == count + 1 && !ctx);
}
