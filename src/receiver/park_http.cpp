#include "park_http.h"
#include "park_video.h"
#include "park_proxy.h"

extern "C" {
#include <libavutil/dict.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
}
#include <arpa/inet.h>
#include <curl/curl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <strings.h>
#include <vector>

namespace allplay {
namespace {
using Bytes = std::vector<uint8_t>;
using Text = std::string_view;
using CurlString = std::unique_ptr<char, decltype(&curl_free)>;
constexpr int64_t maxUrl = 8192;
constexpr size_t maxPlaylist = 1024 * 1024;
constexpr int64_t timeoutUs = 8000000;
constexpr size_t probeBytes = 7;

struct Destination {
    const ParkPhoneMedia* phone = nullptr;
    uint16_t cdn = 0;
    bool publicPort(int port) const { return port == 80 || port == 443 || (cdn && port == cdn); }
};

curl_socket_t openSocket(void* context, curlsocktype purpose, curl_sockaddr* a) {
    // libcurl 8.20 adds SOCK_CLOEXEC before invoking the callback. Accept
    // that flag on stream sockets and keep it set when creating the fd below.
    if (purpose != CURLSOCKTYPE_IPCXN || (a->socktype & ~SOCK_CLOEXEC) != SOCK_STREAM)
        return CURL_SOCKET_BAD;
    const auto& dest = *static_cast<const Destination*>(context);
    if (const auto* media = dest.phone) {
        if (a->family != AF_INET || a->addrlen != sizeof(sockaddr_in)) return CURL_SOCKET_BAD;
        const auto& addr = *reinterpret_cast<const sockaddr_in*>(&a->addr);
        in_addr phone{};
        sockaddr_in local{};
        local.sin_family = AF_INET;
        if (inet_pton(AF_INET, media->phone.c_str(), &phone) != 1 ||
            inet_pton(AF_INET, media->local.c_str(), &local.sin_addr) != 1 ||
            phone.s_addr != addr.sin_addr.s_addr || media->port != ntohs(addr.sin_port))
            return CURL_SOCKET_BAD;
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
        if (fd < 0) return CURL_SOCKET_BAD;
        if (!bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof local)) return fd;
        close(fd);
        return CURL_SOCKET_BAD;
    }
    unsigned port;
    // Check the actual address supplied for *each* connection, including
    // retries and DNS answers for redirected or nested resources.
    if (a->family == AF_INET && a->addrlen == sizeof(sockaddr_in)) {
        const auto& addr = *reinterpret_cast<const sockaddr_in*>(&a->addr);
        if (!parkPublicIp(addr.sin_addr)) return CURL_SOCKET_BAD;
        port = ntohs(addr.sin_port);
    } else if (a->family == AF_INET6 && a->addrlen == sizeof(sockaddr_in6)) {
        const auto& addr = *reinterpret_cast<const sockaddr_in6*>(&a->addr);
        if (addr.sin6_scope_id || !parkPublicIp(addr.sin6_addr)) return CURL_SOCKET_BAD;
        port = ntohs(addr.sin6_port);
    } else return CURL_SOCKET_BAD;
    if (!dest.publicPort(port)) return CURL_SOCKET_BAD;
    return socket(a->family, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
}

int checkPeer(void* context, char* ip, char* local, int port, int) {
    const auto& dest = *static_cast<const Destination*>(context);
    if (const auto* media = dest.phone)
        return ip && local && media->phone == ip && media->local == local && media->port == port
            ? CURL_PREREQFUNC_OK : CURL_PREREQFUNC_ABORT;
    if (!ip || (local && !std::strcmp(ip, local)) || !dest.publicPort(port))
        return CURL_PREREQFUNC_ABORT;
    in_addr v4{};
    in6_addr v6{};
    const bool allowed = (inet_pton(AF_INET, ip, &v4) == 1 && parkPublicIp(v4)) ||
                         (inet_pton(AF_INET6, ip, &v6) == 1 && parkPublicIp(v6));
    return allowed ? CURL_PREREQFUNC_OK : CURL_PREREQFUNC_ABORT;
}

bool validUrl(const char* url, bool secure) {
    if (!url || strnlen(url, maxUrl + 1) > maxUrl) return false;
    const bool tls = !strncasecmp(url, "https://", 8);
    if (!tls && (secure || strncasecmp(url, "http://", 7))) return false;
    for (const unsigned char c : Text(url))
        if (c <= 32 || c == 127 || c == '\\') return false;
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, url, CURLU_DISALLOW_USER)) return false;
    char *p = nullptr;
    if (curl_url_get(parsed.get(), CURLUPART_PORT, &p, CURLU_DEFAULT_PORT)) return false;
    CurlString port(p, curl_free);
    if (std::strcmp(port.get(), tls ? "443" : "80")) return parkCdnPort(url) != 0;
    if (curl_url_get(parsed.get(), CURLUPART_HOST, &p, 0)) return false;
    CurlString host(p, curl_free);
    Text name(host.get());
    if (name.empty()) return false;
    if (name.front() == '[') {
        if (curl_url_get(parsed.get(), CURLUPART_ZONEID, &p, 0) == CURLUE_OK) {
            curl_free(p);
            return false;
        }
        return true;
    }
    if (name.back() == '.') name.remove_suffix(1);
    if (name.find('.') == Text::npos) return false;
    for (const char* suffix : {".localhost", ".local", ".localdomain", ".internal", ".lan", ".home.arpa"}) {
        const size_t n = std::strlen(suffix);
        if (name.size() >= n && !strncasecmp(name.data() + name.size() - n, suffix, n)) return false;
    }
    return true;
}

bool parseInteger(Text s, int64_t& n) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size() && n >= 0;
}

} // namespace

// HLS itself only resolves HTTP(S) playlist children. Give each app origin
// a private alias for this one demuxer. No alias ever goes to DNS or curl.
// Keeping the path intact lets libavformat resolve relative and root links.
class AppOrigins {
public:
    std::string alias(const std::string& url) {
        if (!parkAppUrl(url)) return url;
        size_t scheme = url.find(':') + 1;
        const bool hierarchical = !url.compare(scheme, 2, "//");
        size_t split = hierarchical ? url.find_first_of("/?#", scheme + 2) : scheme;
        if (split == url.npos) split = url.size();
        const auto origin = url.substr(0, split);
        if (origin.size() > 1024) return {};
        auto it = std::find(origins.begin(), origins.end(), origin);
        size_t index = size_t(it - origins.begin());
        if (it == origins.end()) {
            if (origins.size() >= 64) return {};
            origins.push_back(origin);
        }
        auto path = url.substr(split);
        if (!hierarchical || path.empty() || path[0] != '/') path.insert(0, "/");
        return "https://r" + std::to_string(index) + ".park.invalid" + path;
    }

    bool restore(std::string& url) const {
        if (url.compare(0, 9, "https://r")) return true;
        const size_t end = url.find('/', 9);
        if (end == url.npos || end < 9 + suffix.size() ||
            url.compare(end - suffix.size(), suffix.size(), suffix)) return true;
        int64_t id;
        if (!parseInteger(Text(url).substr(9, end - 9 - suffix.size()), id) || size_t(id) >= origins.size())
            return false;
        const auto& origin = origins[size_t(id)];
        url = origin + url.substr(end + (origin.back() == ':' ? 1 : 0));
        return parkAppUrl(url);
    }

    bool playlist(Bytes& bytes) {
        std::string result;
        Text rest(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        while (!rest.empty()) {
            size_t n = rest.find('\n');
            if (n == rest.npos) n = rest.size();
            std::string line(rest.substr(0, n));
            bool cr = !line.empty() && line.back() == '\r';
            if (cr) line.pop_back();
            auto start = line.empty() || line[0] == '#' ? line.find("URI=\"") : 0;
            if (start != line.npos) {
                size_t end = line.size();
                if (line[0] == '#') {
                    start += 5;
                    end = line.find('"', start);
                    if (end == line.npos) return false;
                }
                auto original = line.substr(start, end - start);
                if (parkAppUrl(original)) {
                    auto mapped = alias(original);
                    if (mapped.empty()) return false;
                    line.replace(start, end - start, mapped);
                }
            }
            if (line.size() > 4000) return false;
            result += line;
            if (cr) result += '\r';
            if (n < rest.size()) result += '\n';
            if (result.size() > maxPlaylist) return false;
            rest.remove_prefix(n + (n < rest.size()));
        }
        bytes.assign(result.begin(), result.end());
        return true;
    }

private:
    static constexpr Text suffix = ".park.invalid";
    std::vector<std::string> origins;
};

namespace {
// One curl multi handle per AVIO. Pull on the decoder thread only, without
// a background downloader, unbounded response buffer or global credentials.
class Stream {
public:
    Stream(AVIOInterruptCB cb, int64_t base, int64_t end,
           const std::shared_ptr<ParkResources>& context, AppOrigins& aliases) :
        resources(context), origins(aliases), cancel(cb), origin(base), length(end > base ? end - base : -1), bounded(end > base) {}
    ~Stream() {
        stop();
        if (easy) curl_easy_cleanup(easy);
        if (multi) curl_multi_cleanup(multi);
    }
    int start(const char* url);
    const char* effective() const { return address.c_str(); }
    bool playlist() const { return !manifest.empty(); }
    bool seekable() const { return playlist() || (length >= 0 && !noRanges); }
    static int read(void*, uint8_t*, int);
    static int64_t seek(void*, int64_t, int);
    void attach(AVIOContext*);

private:
    const ParkPhoneMedia* phoneMedia(const std::string& url) const {
        if (!resources || !resources->phoneMedia || !resources->phoneMedia->matches(url)) return nullptr;
        return resources->phoneMedia.get();
    }
    bool cancelled() const { return cancel.callback && cancel.callback(cancel.opaque); }
    static int progress(void* self, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return static_cast<Stream*>(self)->cancelled() ? 1 : 0;
    }
    static size_t header(char*, size_t, size_t, void*);
    static size_t write(char*, size_t, size_t, void*);
    void stop();
    int request();
    int pump(size_t wanted, int64_t deadline);
    int prepare(int64_t deadline);
    int readManifest(int64_t deadline);
    std::shared_ptr<ParkResources> resources;
    Destination destination;
    AppOrigins& origins;
    ParkProxyTunnel tunnel;
    Bytes local;
    AVIOInterruptCB cancel;
    int64_t origin, length, pos = 0;
    bool bounded;
    std::string address;
    CURL* easy = nullptr;
    CURLM* multi = nullptr;
    bool attached = false, paused = false, finished = false, noRanges = false, redirect = false;
    int failure = 0;
    int64_t rangeStart = -1, rangeEnd = -1, resourceSize = -1;
    std::array<uint8_t, 128 * 1024> queue;
    size_t first = 0, last = 0;
    Bytes manifest;
    struct Location { const AVClass* type; const char* url; } location{};
};

void Stream::stop() {
    if (attached) curl_multi_remove_handle(multi, easy);
    tunnel.stop();
    attached = paused = finished = redirect = false;
    first = last = 0;
    failure = 0;
    rangeStart = rangeEnd = resourceSize = -1;
}

size_t Stream::header(char* data, size_t size, size_t count, void* opaque) {
    auto& s = *static_cast<Stream*>(opaque);
    Text line(data, size * count);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' '))
        line.remove_suffix(1);
    if (line.size() >= 12 && line.substr(0, 5) == "HTTP/") {
        const auto space = line.find(' ');
        s.redirect = space != Text::npos && space + 1 < line.size() && line[space + 1] == '3';
        s.noRanges = false;
    }
    if (s.redirect) return size * count;
    if (line.size() >= 14 && !strncasecmp(data, "Content-Range:", 14)) {
        line.remove_prefix(14);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        const auto dash = line.find('-'), slash = line.find('/');
        if (line.size() < 9 || strncasecmp(line.data(), "bytes ", 6) ||
            dash == Text::npos || dash < 7 || slash == Text::npos || slash <= dash ||
            !parseInteger(line.substr(6, dash-6), s.rangeStart) ||
            !parseInteger(line.substr(dash+1, slash-dash-1), s.rangeEnd) ||
            s.rangeEnd < s.rangeStart || s.rangeEnd == INT64_MAX ||
            (line.substr(slash+1) != "*" && (!parseInteger(line.substr(slash+1), s.resourceSize) ||
                                             s.resourceSize <= s.rangeEnd)))
            return 0;
    }
    if (line.size() == 19 && !strncasecmp(data, "Accept-Ranges: none", 19)) s.noRanges = true;
    return size * count;
}

size_t Stream::write(char* data, size_t size, size_t count, void* opaque) {
    auto& s = *static_cast<Stream*>(opaque);
    const auto n = size * count;
    if (s.cancelled()) return 0;
    // CURLINFO_REDIRECT_URL is finalized only when the transfer completes.
    // Consume the (sometimes nonempty) redirect body without queuing it.
    if (s.redirect) return n;
    if (n > s.queue.size() - s.last) {
        s.paused = true;
        return CURL_WRITEFUNC_PAUSE;
    }
    std::memcpy(s.queue.data() + s.last, data, n);
    s.last += n;
    return n;
}

int Stream::request() {
    stop();
    curl_easy_reset(easy);
    // Decide afresh after every redirect or seek. Public CDN requests never
    // receive the exception for the controller's literal IP and media port.
    destination = {phoneMedia(address), parkCdnPort(address)};
    if (curl_easy_setopt(easy, CURLOPT_URL, address.c_str()) ||
        curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https") ||
        curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L) ||
        curl_easy_setopt(easy, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L) ||
        curl_easy_setopt(easy, CURLOPT_PROXY, "") ||
        curl_easy_setopt(easy, CURLOPT_NOPROXY, "*") ||
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L) ||
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L) ||
        curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_1_1)) ||
        curl_easy_setopt(easy, CURLOPT_OPENSOCKETFUNCTION, openSocket) ||
        curl_easy_setopt(easy, CURLOPT_OPENSOCKETDATA, &destination) ||
        curl_easy_setopt(easy, CURLOPT_PREREQFUNCTION, checkPeer) ||
        curl_easy_setopt(easy, CURLOPT_PREREQDATA, &destination) ||
        curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L) ||
        curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 4500L) ||
        curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, header) ||
        curl_easy_setopt(easy, CURLOPT_HEADERDATA, this) ||
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write) ||
        curl_easy_setopt(easy, CURLOPT_WRITEDATA, this) ||
        curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L) ||
        curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, progress) ||
        curl_easy_setopt(easy, CURLOPT_XFERINFODATA, this) ||
        curl_easy_setopt(easy, CURLOPT_USERAGENT, "AllPlay/1.0"))
        return AVERROR(EIO);
    if (pos > INT64_MAX - origin) return AVERROR(EINVAL);
    if (origin + pos || bounded) {
        auto range = std::to_string(origin + pos) + "-";
        if (bounded) range += std::to_string(origin + length - 1);
        if (curl_easy_setopt(easy, CURLOPT_RANGE, range.c_str())) return AVERROR(EIO);
    }
    if (resources && resources->proxy &&
        !tunnel.configure(easy, resources->proxy, address, [this] { return cancelled(); }))
        return AVERROR(EACCES);
    if (curl_multi_add_handle(multi, easy) != CURLM_OK) return AVERROR(EIO);
    attached = true;
    return 0;
}

int Stream::pump(size_t wanted, int64_t deadline) {
    if (first == last) first = last = 0;
    while (last - first < wanted) {
        if (cancelled()) return AVERROR_EXIT;
        if (av_gettime_relative() >= deadline) return AVERROR(ETIMEDOUT);
        if (failure) return failure;
        if (finished) return AVERROR_EOF;
        if (paused) {
            paused = false;
            if (curl_easy_pause(easy, CURLPAUSE_CONT)) return AVERROR(EIO);
        }
        int running = 0;
        if (curl_multi_perform(multi, &running) != CURLM_OK) return AVERROR(EIO);
        int pending;
        while (auto* msg = curl_multi_info_read(multi, &pending)) {
            if (msg->msg != CURLMSG_DONE) continue;
            finished = true;
            if (msg->data.result != CURLE_OK) {
                failure = cancelled() ? AVERROR_EXIT : AVERROR(EIO);
                if (failure != AVERROR_EXIT)
                    std::fprintf(stderr, "[ParkVideo] network=curl_error code=%d\n", int(msg->data.result));
            }
        }
        if (last - first >= wanted) break;
        if (!finished && curl_multi_poll(multi, nullptr, 0, 30, nullptr) != CURLM_OK)
            return AVERROR(EIO);
    }
    return cancelled() ? AVERROR_EXIT : 0;
}

int Stream::prepare(int64_t deadline) {
    for (int redirects = 0; redirects <= 5; ++redirects) {
        if (cancelled()) return AVERROR_EXIT;
        int result = request();
        if (result < 0) return result;
        result = pump(pos || origin ? 1 : probeBytes, deadline);
        long code = 0;
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
        if (code >= 400) std::fprintf(stderr, "[ParkVideo] network=http_error status=%ld\n", code);
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            char* next = nullptr;
            if (curl_easy_getinfo(easy, CURLINFO_REDIRECT_URL, &next) ||
                !next || (!validUrl(next, !strncasecmp(address.c_str(), "https://", 8)) &&
                    !(phoneMedia(address) && phoneMedia(next)) &&
                    !(resources && resources->proxy && ParkProxy::isPhoneLocal(address) &&
                      ParkProxy::isPhoneLocal(next) && !strncasecmp(next, address.c_str(),
                          !strncasecmp(address.c_str(), "https://", 8) ? 8 : 7))))
                return AVERROR(EACCES);
            address.assign(next);
            continue;
        }
        if (result < 0 && !(result == AVERROR_EOF && last)) return result;
        if (code == 206) {
            if (rangeStart != origin + pos || rangeEnd < rangeStart) return AVERROR(EIO);
            if (bounded && rangeEnd < origin + length - 1) return AVERROR(EIO);
            if (!bounded && resourceSize > origin) length = resourceSize - origin;
        } else if (code == 200 && origin + pos == 0) {
            curl_off_t bytes = -1;
            if (!bounded && !curl_easy_getinfo(easy, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &bytes) && bytes >= 0)
                length = bytes;
        } else return AVERROR(EIO);
        return 0;
    }
    return AVERROR(ELOOP);
}

// Validate an entire playlist before FFmpeg can act on any of its tags.
// This player accepts clear media only and never loads key resources.
int Stream::readManifest(int64_t deadline) {
    if (length > int64_t(maxPlaylist)) return AVERROR(EFBIG);
    while (local.empty()) {
        if (last - first > maxPlaylist - manifest.size()) return AVERROR(EFBIG);
        manifest.insert(manifest.end(), queue.begin() + first, queue.begin() + last);
        first = last;
        const int ret = pump(1, deadline);
        if (ret == AVERROR_EOF) break;
        if (ret < 0) return ret;
    }
    if (!local.empty()) manifest.swap(local);
    Text data(reinterpret_cast<const char*>(manifest.data()), manifest.size());
    if (data.find('\0') != Text::npos || data.find("#EXT-X-KEY:") != Text::npos ||
        data.find("#EXT-X-SESSION-KEY:") != Text::npos) return AVERROR_INVALIDDATA;
    unsigned variants = 0, lines = 0;
    while (!data.empty()) {
        const auto end = data.find('\n');
        const auto line = data.substr(0, end);
        if (++lines > 32000 || line.size() > 4000) return AVERROR(EFBIG);
        if ((line.find("#EXT-X-STREAM-INF:") == 0 || line.find("#EXT-X-MEDIA:") == 0) &&
            ++variants > 24) return AVERROR(EFBIG);
        if (end == Text::npos) break;
        data.remove_prefix(end+1);
    }
    if (resources && resources->fetch && !origins.playlist(manifest)) return AVERROR_INVALIDDATA;
    stop();
    length = int64_t(manifest.size());
    return 0;
}

int Stream::start(const char* url) {
    if (!url || strnlen(url, maxUrl + 1) > maxUrl) return AVERROR(EACCES);
    address = url;
    if (!origins.restore(address)) return AVERROR(EACCES);
    for (int hops = 0; parkAppUrl(address); ++hops) {
        if (hops > 5) return AVERROR(ELOOP);
        if (!resources || !resources->fetch) return AVERROR(EACCES);
        ParkResource response;
        if (!resources->fetch(address, response, [this] { return cancelled(); }))
            return cancelled() ? AVERROR_EXIT : AVERROR(EIO);
        if (cancelled()) return AVERROR_EXIT;
        if (!response.redirect.empty()) {
            address = std::move(response.redirect);
            if (address.find('\0') != std::string::npos) return AVERROR(EACCES);
            continue;
        }
        local = std::move(response.bytes);
        if (local.size() > 7 * 1024 * 1024 || origin >= int64_t(local.size()) ||
            (bounded && length > int64_t(local.size()) - origin)) return AVERROR_INVALIDDATA;
        if (!bounded) length = int64_t(local.size()) - origin;
        address = origins.alias(address);
        if (address.empty()) return AVERROR_INVALIDDATA;
        if (local.size() >= probeBytes && !std::memcmp(local.data(), "#EXTM3U", probeBytes)) {
            if (origin || bounded) return AVERROR_INVALIDDATA;
            return readManifest(0);
        }
        return 0;
    }
    if (!validUrl(address.c_str(), false) && !phoneMedia(address) &&
        !(resources && resources->proxy && ParkProxy::isPhoneLocal(address))) return AVERROR(EACCES);
    multi = curl_multi_init();
    easy = curl_easy_init();
    if (!multi || !easy) return AVERROR(ENOMEM);
    const auto deadline = av_gettime_relative() + timeoutUs;
    const int ret = prepare(deadline);
    if (ret < 0) return ret;
    if (last >= probeBytes && !std::memcmp(queue.data(), "#EXTM3U", probeBytes))
        return readManifest(deadline);
    return 0;
}

int Stream::read(void* opaque, uint8_t* out, int count) {
    auto& s = *static_cast<Stream*>(opaque);
    if (s.cancelled()) return AVERROR_EXIT;
    if (count <= 0) return AVERROR(EINVAL);
    if (s.length >= 0) {
        if (s.pos >= s.length) return AVERROR_EOF;
        count = int(std::min<int64_t>(count, s.length - s.pos));
    }
    if (!s.local.empty()) {
        std::memcpy(out, s.local.data() + s.origin + s.pos, count);
    } else if (s.playlist()) {
        std::memcpy(out, s.manifest.data() + s.pos, count);
    } else {
        const auto deadline = av_gettime_relative() + timeoutUs;
        int ret;
        if (!s.attached) {
            try { ret = s.prepare(deadline); }
            catch (...) { return AVERROR(ENOMEM); }
            if (ret < 0) { s.stop(); return ret; }
        }
        ret = s.pump(1, deadline);
        if (ret == AVERROR_EOF && !s.bounded && s.pos < s.length && s.rangeStart >= 0 &&
            s.rangeEnd + 1 == s.pos + s.origin) {
            // Some CDNs cap open-ended ranges at a fixed chunk length.
            s.stop();
            try { ret = s.prepare(deadline); }
            catch (...) { return AVERROR(ENOMEM); }
            if (ret < 0) s.stop();
        }
        if (ret < 0) return ret;
        count = std::min(count, int(s.last - s.first));
        std::memcpy(out, s.queue.data() + s.first, count);
        s.first += count;
    }
    s.pos += count;
    return count;
}

int64_t Stream::seek(void* opaque, int64_t offset, int whence) {
    auto& s = *static_cast<Stream*>(opaque);
    if (s.cancelled()) return AVERROR_EXIT;
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return s.length >= 0 ? s.length : AVERROR(ENOSYS);
    int64_t from = 0;
    if (whence == SEEK_CUR) from = s.pos;
    else if (whence == SEEK_END && s.length >= 0) from = s.length;
    else if (whence != SEEK_SET) return AVERROR(EINVAL);
    if (offset < -from || offset > INT64_MAX - from) return AVERROR(EINVAL);
    const int64_t to = from + offset;
    if (to == s.pos) return to;
    if ((s.length >= 0 && to > s.length) || (s.noRanges && !s.playlist())) return AVERROR(EINVAL);
    s.stop();
    s.pos = to;
    return to;
}

// HLS asks a child AVIO for "location" before resolving relative links.
// Expose only the final URL, with no protocol object or network options.
void Stream::attach(AVIOContext* io) {
    static const auto opts = [] {
        std::array<AVOption, 2> a{};
        a[0].name = "location";
        a[0].type = AV_OPT_TYPE_STRING;
        a[0].offset = offsetof(Location, url);
        a[0].flags = AV_OPT_FLAG_READONLY | AV_OPT_FLAG_EXPORT;
        return a;
    }();
    static const AVClass child = [] {
        AVClass c{};
        c.class_name = "ParkLocation";
        c.item_name = av_default_item_name;
        c.version = LIBAVUTIL_VERSION_INT;
        c.option = opts.data();
        return c;
    }();
    static const AVClass parent = [] {
        AVClass c{};
        c.class_name = "ParkIO";
        c.item_name = av_default_item_name;
        c.version = LIBAVUTIL_VERSION_INT;
        c.child_next = [](void* obj, void* prev) -> void* {
            auto* s = static_cast<Stream*>(static_cast<AVIOContext*>(obj)->opaque);
            return prev || !s ? nullptr : &s->location;
        };
        return c;
    }();
    io->seekable = seekable() ? AVIO_SEEKABLE_NORMAL : 0;
    if (playlist()) {
        location = {&child, address.c_str()};
        io->av_class = &parent;
    }
}

void release(AVIOContext* io) {
    if (!io) return;
    auto* stream = static_cast<Stream*>(io->opaque);
    av_freep(&io->buffer);
    avio_context_free(&io);
    delete stream;
}

} // namespace

int ParkHttp::interrupted(void* opaque) {
    const auto& self = *static_cast<ParkHttp*>(opaque);
    return (self.openDeadline_ && av_gettime_relative() >= self.openDeadline_) ||
           (self.cancel_.callback && self.cancel_.callback(self.cancel_.opaque));
}

int ParkHttp::openChild(AVFormatContext* ctx, AVIOContext** out, const char* url,
                        int flags, AVDictionary** options) {
    if (!out || !ctx || !ctx->opaque || flags != AVIO_FLAG_READ) return AVERROR(EACCES);
    *out = nullptr;
    auto& self = *static_cast<ParkHttp*>(ctx->opaque);
    if (interrupted(&self)) return AVERROR_EXIT;
    if (self.streams_ >= 16) return AVERROR(EMFILE);
    int64_t base = 0, end = -1;
    // Only the two HLS byte bounds are consumed. No headers, credentials,
    // protocol overrides, proxy options or key material pass through.
    if (options && *options) {
        if (auto* entry = av_dict_get(*options, "offset", nullptr, 0))
            if (!parseInteger(entry->value, base)) return AVERROR(EINVAL);
        if (auto* entry = av_dict_get(*options, "end_offset", nullptr, 0))
            if (!parseInteger(entry->value, end) || end <= base) return AVERROR(EINVAL);
    }
    try {
        auto stream = std::make_unique<Stream>(AVIOInterruptCB{interrupted, &self}, base, end, self.resources_, *self.origins_);
        int ret = stream->start(url);
        if (ret < 0) {
            if (ret != AVERROR_EXIT)
                std::fprintf(stderr, "[ParkVideo] source=%s open_error=%d\n",
                             self.primary_ ? "child" : "initial", ret);
            return ret;
        }
        if (!self.primary_)
            std::fprintf(stderr, "[ParkVideo] source=opened playlist=%d range=%d\n",
                         int(stream->playlist()), int(stream->seekable()));
        constexpr int capacity = 32768;
        auto* buffer = static_cast<uint8_t*>(av_malloc(capacity));
        if (!buffer) return AVERROR(ENOMEM);
        auto* io = avio_alloc_context(buffer, capacity, 0, stream.get(), Stream::read, nullptr, Stream::seek);
        if (!io) { av_free(buffer); return AVERROR(ENOMEM); }
        stream->attach(io);
        stream.release();
        ++self.streams_;
        *out = io;
        return 0;
    } catch (...) {
        return AVERROR(ENOMEM);
    }
}

int ParkHttp::closeChild(AVFormatContext* ctx, AVIOContext* io) {
    if (!io) return 0;
    auto& self = *static_cast<ParkHttp*>(ctx->opaque);
    if (io == self.primary_) self.primary_ = nullptr;
    if (self.streams_) --self.streams_;
    release(io);
    return 0;
}

int ParkHttp::open(AVFormatContext** out, const std::string& url) {
    if (!out || *out || primary_ || url.find('\0') != std::string::npos ||
        !cancel_.callback || interrupted(this)) return AVERROR(EINVAL);
    static const auto init = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (init != CURLE_OK || !(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_ASYNCHDNS))
        return AVERROR(ENOSYS);
    origins_ = std::make_shared<AppOrigins>();
    auto* ctx = avformat_alloc_context();
    if (!ctx) return AVERROR(ENOMEM);
    openDeadline_ = av_gettime_relative() + 20000000;
    ctx->interrupt_callback = {interrupted, this};
    ctx->max_streams = 24;
    ctx->max_index_size = 4 * 1024 * 1024;
    ctx->probesize = 2 * 1024 * 1024;
    ctx->max_analyze_duration = 3 * AV_TIME_BASE;
    ctx->opaque = this;
    ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
    ctx->io_open = openChild;
    ctx->io_close2 = closeChild;

    int ret = openChild(ctx, &primary_, url.c_str(), AVIO_FLAG_READ, nullptr);
    if (ret >= 0) {
        ctx->pb = primary_;
        const auto* stream = static_cast<const Stream*>(primary_->opaque);
        AVDictionary* options = nullptr;
        // The HLS keep-alive implementation expects a built-in URLContext.
        // Always dispatch playlist refreshes and segments through openChild.
        const char* formats = stream->playlist()
            ? "hls,mov,mp4,m4a,3gp,3g2,mj2,mpegts,aac,mp3,ac3,eac3,webvtt"
            : "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,mpegts,mpeg,flv";
        if (av_dict_set(&options, "protocol_whitelist", "none", 0) < 0 ||
            av_dict_set(&options, "format_whitelist", formats, 0) < 0 ||
            av_dict_set(&options, "http_persistent", "0", 0) < 0 ||
            av_dict_set(&options, "http_multiple", "0", 0) < 0 ||
            av_dict_set(&options, "max_reload", "3", 0) < 0 ||
            av_dict_set(&options, "m3u8_hold_counters", "4", 0) < 0)
            ret = AVERROR(ENOMEM);
        else
            ret = avformat_open_input(&ctx, stream->effective(),
                                      stream->playlist() ? av_find_input_format("hls") : nullptr, &options);
        av_dict_free(&options);
    }
    openDeadline_ = 0;
    if (ret < 0) {
        avformat_free_context(ctx);
        release(primary_);
        primary_ = nullptr;
        streams_ = 0;
        return ret;
    }
    *out = ctx;
    return 0;
}

void ParkHttp::close(AVFormatContext** context) {
    if (context && *context) avformat_close_input(context);
    release(primary_);
    primary_ = nullptr;
    streams_ = 0;
}

} // namespace allplay
