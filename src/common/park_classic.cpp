#include "park_classic.h"
#include "park_resources.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <strings.h>

namespace allplay {
namespace {
using namespace core::bplist;
using namespace core::airplay;
using Text = std::string_view;
constexpr double maxSeconds = 7 * 86400.;

bool equals(Text s, Text key) {
    return s.size() == key.size() && !strncasecmp(s.data(), key.data(), key.size());
}

Text route(const RtspRequest& req) {
    Text path(req.uri);
    path = path.substr(0, path.find('?'));
    // RTSP may use the absolute form. Do not dispatch on the suffix of
    // an arbitrary resource path or on a path embedded in a query.
    if (equals(path.substr(0, 7), "rtsp://") || equals(path.substr(0, 7), "http://")) {
        auto slash = path.find('/', 7);
        if (slash == Text::npos || slash == 7) return {};
        path.remove_prefix(slash);
    }
    for (const char* known : {"/play", "/rate", "/scrub", "/playback-info", "/stop", "/action", "/reverse"})
        if (equals(path, known)) return known;
    return {};
}

bool sessionName(Text value) {
    return !value.empty() && value.size() <= 128 &&
        value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._") == Text::npos;
}

bool decimal(Text text, double& out) {
    if (text.empty() || text.size() > 32) return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), out);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() &&
           std::isfinite(out) && out >= 0;
}

bool query(const std::string& uri, Text name, double& out) {
    auto offset = uri.find('?');
    bool found = false;
    while (offset != Text::npos) {
        auto start = offset + 1;
        offset = uri.find('&', start);
        const Text part = Text(uri).substr(start, offset - start);
        const auto eq = part.find('=');
        if (part.substr(0, eq) != name) continue;
        if (found || eq == Text::npos || !decimal(part.substr(eq + 1), out)) return false;
        found = true;
    }
    return found;
}

struct Play {
    std::string url, uuid;
    double seconds = 0, fraction = 0;
};

double number(const NodePtr& node) {
    if (!node) return -1;
    if (node->type == NodeType::Real) return node->r;
    if (node->type == NodeType::Uint) return double(node->u);
    if (node->type == NodeType::Int) return double(node->i);
    return -1;
}

bool parsePlay(const std::vector<uint8_t>& body, Play& play) {
    if (body.empty() || body.size() > 1024 * 1024) return false;
    Text text(reinterpret_cast<const char*>(body.data()), body.size());
    if (text.substr(0, 8) == "bplist00") {
        auto root = parse(body.data(), body.size());
        play.url = strOf(dictGet(root, "Content-Location"));
        play.uuid = strOf(dictGet(root, "uuid"));
        if (play.uuid.size() > 256) return false;
        auto position = dictGet(root, "Start-Position-Seconds");
        auto fraction = dictGet(root, "Start-Position");
        if (position) play.seconds = number(position);
        else if (fraction && fraction->type == NodeType::Dict) {
            const double scale = number(dictGet(fraction, "timescale"));
            if (!std::isfinite(scale) || scale <= 0) return false;
            play.seconds = number(dictGet(fraction, "value")) / scale;
        } else if (fraction) play.fraction = number(fraction);
    } else {
        // Text/parameters form, with no request headers forwarded to curl.
        if (text.size() > 16384 || text.find('\0') != Text::npos) return false;
        while (!text.empty()) {
            const auto end = text.find('\n');
            auto line = text.substr(0, end);
            text.remove_prefix(end == Text::npos ? text.size() : end + 1);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.empty()) continue;
            auto sep = line.find(':');
            if (sep == Text::npos) return false;
            const auto key = line.substr(0, sep);
            auto value = line.substr(sep + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
            if (equals(key, "Content-Location")) {
                if (!play.url.empty()) return false;
                play.url = value;
            } else if (equals(key, "Start-Position-Seconds")) {
                if (!decimal(value, play.seconds)) return false;
            } else if (equals(key, "Start-Position") && !decimal(value, play.fraction)) return false;
        }
    }
    if (play.url.empty() || play.url.size() > 8192) return false;
    for (unsigned char c : play.url) if (c <= 32 || c == 127 || c == '\\') return false;
    return play.seconds >= 0 && play.seconds <= maxSeconds &&
           play.fraction >= 0 && play.fraction <= 1 && !(play.seconds && play.fraction);
}

RtspResponse bodyResponse(const char* type, const std::string& body) {
    auto r = RtspResponse::ok();
    r.setHeader("Content-Type", type);
    r.body.assign(body.begin(), body.end());
    return r;
}

std::string xml(Text value) {
    std::string result;
    for (char c : value) {
        if (c == '&') result += "&amp;";
        else if (c == '<') result += "&lt;";
        else if (c == '>') result += "&gt;";
        else result += c;
    }
    return result;
}

std::string realTag(double value) {
    char buffer[48];
    const auto end = std::to_chars(buffer, buffer + sizeof buffer,
                                   std::isfinite(value) && value >= 0 ? value : 0.,
                                   std::chars_format::fixed, 6);
    if (end.ec != std::errc{}) return "<real>0</real>";
    return "<real>" + std::string(buffer, end.ptr) + "</real>";
}

RtspResponse status(const ParkState& s) {
    auto ranges = [](double duration) {
        return "<array><dict><key>start</key><real>0</real><key>duration</key>" +
               realTag(duration) + "</dict></array>";
    };
    const std::string ready = s.prepared ? "<true/>" : "<false/>";
    return bodyResponse("text/x-apple-plist+xml",
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>duration</key>" + realTag(s.duration) +
        "<key>position</key>" + realTag(s.position) +
        "<key>rate</key>" + realTag(s.playing ? 1. : 0.) +
        "<key>readyToPlay</key>" + ready +
        "<key>playbackLikelyToKeepUp</key>" + ready +
        "<key>playbackBufferEmpty</key>" + (s.prepared ? "<false/>" : "<true/>") +
        "<key>playbackBufferFull</key><false/>"
        "<key>loadedTimeRanges</key>" + ranges(s.buffered) +
        "<key>seekableTimeRanges</key>" + ranges(s.duration) + "</dict></plist>");
}

std::string resourceEvent(const std::string& session, const std::string& url, uint64_t id) {
    // Only emit a URL explicitly requested by the current media worker.
    // No cookies, application headers or proxy configuration are copied.
    auto body = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>type</key><string>unhandledURLRequest</string>"
        "<key>sessionID</key><integer>1</integer><key>request</key><dict>"
        "<key>sessionID</key><integer>1</integer>"
        "<key>FCUP_Response_ClientInfo</key><integer>1</integer>"
        "<key>FCUP_Response_ClientRef</key><integer>40030004</integer>"
        "<key>FCUP_Response_RequestID</key><integer>" + std::to_string(id) + "</integer>"
        "<key>FCUP_Response_URL</key><string>" + xml(url) + "</string>"
        "<key>FCUP_Response_Headers</key><dict><key>X-Playback-Session-Id</key>"
        "<string>" + session + "</string></dict></dict></dict></plist>";
    return "POST /event HTTP/1.1\r\nX-Apple-Session-ID: " + session +
           "\r\nContent-Type: text/x-apple-plist+xml\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n\r\n" + body;
}
} // namespace

void ParkClassic::stopItem() {
    if (transfer_) transfer_->close();
    transfer_.reset();
    if (active_) video_.stop();
    active_ = false;
    session_.clear();
    uuid_.clear();
    fraction_ = 0;
}

void ParkClassic::reset() {
    stopItem();
    reverse_.reset();
    reverseSession_.clear();
}

void ParkClassic::tick() {
    if (!active_) return;
    if (!video_.allowed()) { reset(); return; }
    const auto state = video_.state();
    if (!state.active) { stopItem(); return; }
    if (fraction_ > 0 && state.prepared && state.duration > 0) {
        video_.seek(state.duration * fraction_);
        fraction_ = 0;
    }
}

bool ParkClassic::handles(const RtspRequest& req) {
    return !route(req).empty();
}

RtspResponse ParkClassic::handle(const RtspRequest& req, std::shared_ptr<const ParkProxy> proxy) {
    const auto path = route(req);
    if (path.empty()) return RtspResponse::notFound();
    const RtspResponse denied{403, "Forbidden", {}, {}};
    const RtspResponse conflict{409, "Conflict", {}, {}};
    if (!req.encrypted || !req.verifiedPeer.valid) return denied;
    if (!video_.allowed()) { reset(); return denied; }
    if (req.version != "HTTP/1.1" && req.version != "HTTP/1.0" &&
        req.version != "RTSP/1.0") return RtspResponse::badRequest();
    if (req.method != (path == "/playback-info" ? "GET" : "POST") &&
        !(req.method == "GET" && path == "/scrub")) return {405, "Method Not Allowed", {}, {}};
    auto session = req.header("X-Apple-Session-ID");
    if (!session.empty() && !sessionName(session)) return RtspResponse::badRequest();
    if (path == "/reverse") {
        if (!req.reverse || req.version != "HTTP/1.1" || !sessionName(session) ||
            !equals(req.header("Upgrade"), "PTTH/1.0") || !equals(req.header("Connection"), "Upgrade"))
            return RtspResponse::badRequest();
        if (active_ || reverse_) return conflict;
        reverse_ = req.reverse;
        reverseSession_ = session;
        return {101, "Switching Protocols", {{"Connection","Upgrade"}, {"Upgrade","PTTH/1.0"}}, {}};
    }
    if (reverse_ && (reverseSession_ != session || req.reverse != reverse_)) return denied;
    if (active_ && session_ != session) return denied;
    if (path == "/play") {
        Play play;
        if (!parsePlay(req.body, play)) return RtspResponse::badRequest();
        const bool app = parkAppUrl(play.url);
        if (app && !reverse_) return RtspResponse::notImplemented();
        if (!app) {
            const Text url(play.url);
            auto start = url.substr(0, 8) == "https://" ? 8 : url.substr(0, 7) == "http://" ? 7 : 0;
            if (!start) return RtspResponse::badRequest();
            const auto authority = url.substr(start, url.find_first_of("/?#", start) - start);
            if (authority.empty() || authority.find('@') != Text::npos) return RtspResponse::badRequest();
        }
        std::shared_ptr<ParkResourceChannel> transfer;
        std::shared_ptr<ParkResources> resources;
        if (reverse_) {
            // The queue holds just a weak reference. Closing the resource
            // channel discards an unsent event with its playback item.
            auto send = [reverse = reverse_, session, event = ReverseEvents::Event{}]
                        (uint64_t id, const std::string& url) mutable {
                event = std::make_shared<const std::string>(resourceEvent(session, url, id));
                return reverse->post(event);
            };
            transfer = std::make_shared<ParkResourceChannel>(std::move(send));
            resources = transfer->resources(std::move(proxy));
        } else if (proxy) {
            resources = std::make_shared<ParkResources>();
            resources->proxy = std::move(proxy);
        }
        stopItem();
        if (!video_.loadWithResources(play.url, play.seconds, resources)) return RtspResponse::badRequest();
        active_ = true;
        session_ = std::move(session);
        uuid_ = std::move(play.uuid);
        transfer_ = std::move(transfer);
        fraction_ = play.fraction;
        if (!video_.allowed()) { reset(); return denied; }
        video_.show();
        video_.play(true);
        std::fprintf(stderr, "[ParkVideo] classic=play source=%s\n", app ? "reverse" : "direct");
        return RtspResponse::ok();
    }
    if (!active_) return conflict;
    if (path == "/stop") {
        stopItem();
    } else if (path == "/playback-info") {
        return status(video_.state());
    } else if (path == "/scrub" && req.method == "GET") {
        auto s = video_.state();
        return bodyResponse("text/parameters", "duration: " + std::to_string(s.duration) +
                            "\r\nposition: " + std::to_string(s.position) + "\r\n");
    } else if (path == "/scrub") {
        double position;
        if (!query(req.uri, "position", position) || position > maxSeconds) return RtspResponse::badRequest();
        fraction_ = 0;
        video_.seek(position);
    } else if (path == "/rate") {
        double rate;
        if (!query(req.uri, "value", rate) || (rate != 0 && rate != 1)) return RtspResponse::badRequest();
        video_.play(rate == 1);
    } else if (path == "/action") {
        if (req.body.size() > 8 * 1024 * 1024) return RtspResponse::badRequest();
        auto root = parse(req.body.data(), req.body.size());
        auto type = strOf(dictGet(root, "type"));
        auto params = dictGet(root, "params");
        if (type == "unhandledURLResponse") {
            if (!transfer_ || !transfer_->answer(params)) return conflict;
        } else if (type == "playlistRemove") {
            if (uuid_.empty() || strOf(dictGet(dictGet(params, "item"), "uuid")) != uuid_) return conflict;
            stopItem();
        } else return type.empty() ? RtspResponse::badRequest() : RtspResponse::notImplemented();
    }
    return RtspResponse::ok();
}
} // namespace allplay
