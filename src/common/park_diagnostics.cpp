#include "park_protocol.h"
#include "airplay/info.h"
#include "airplay/rtsp.h"
#include "common/log.h"
#include "iap2/wireless_client.h"
#include <openssl/evp.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace allplay {
namespace {
using namespace core::bplist;

// Never stringify the original plist. Addresses, credentials and opaque blobs
// may be nested inside either command, including outside the "params" field.
bool fieldName(const std::string& key) {
    constexpr char letters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    return !key.empty() && key.size() <= 64 && key.find_first_of(letters) == 0 &&
           key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
               == std::string::npos;
}

std::string lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

bool privateField(const std::string& key) {
    for (auto part : {"token", "secret", "pass", "credential", "auth", "cookie", "header", "key",
                      "cert", "seed", "nonce", "signature", "session", "account", "user", "uuid",
                      "address", "host", "url", "uri", "path", "location", "title", "serial", "macaddr",
                      "identifier", "identity", "psk", "ticket", "bearer", "salt", "email"})
        if (key.find(part) != std::string::npos) return true;
    return key == "ip" || key == "pi" || key == "pk" || key == "pin" || endsWith(key, "id");
}

bool numericSetting(const std::string& key) {
    for (auto suffix : {"width", "height", "widthpixels", "heightpixels", "pixels", "resolution",
                        "fps", "rate", "bandwidth", "quality", "level", "tier", "profile", "codec",
                        "format", "mode", "version", "flags", "features", "capabilities", "type",
                        "volume", "scale", "latency", "duration", "interval", "timeout", "size",
                        "channels", "depth", "range", "port", "protocol", "enabled", "enable", "allowed"})
        if (endsWith(key, suffix)) return true;
    return false;
}

// Free-form strings stay private. Only recognizable media/proxy values and
// short numeric settings represented as text can appear verbatim.
bool knownValue(const std::string& key, const std::string& value) {
    if (value.empty() || value.size() > 40) return false;
    const auto s = lower(value);
    for (auto v : {"h264", "h.264", "h265", "h.265", "hevc", "avc", "av1", "vp9", "aac", "opus",
                   "mp4", "hls", "dash", "sdr", "hdr", "hdr10", "hlg", "dolbyvision",
                   "baseline", "main", "high", "low", "medium", "auto", "none", "direct",
                   "http", "https", "socks", "socks5", "tcp", "udp", "true", "false"})
        if (s == v) return true;
    for (std::string_view codec : {"avc1", "avc3", "hev1", "hvc1", "av01", "mp4a"}) {
        if (s == codec || (s.size() > codec.size() && s.compare(0, codec.size(), codec) == 0 &&
            s[codec.size()] == '.' &&
            s.find_first_not_of("0123456789abcdefhlm.", codec.size() + 1) == std::string::npos)) return true;
    }
    if (!numericSetting(key) || s.size() > 12) return false;
    const auto sep = s.find_first_not_of("0123456789");
    if (sep == std::string::npos) return true;
    if (!sep) return false;
    if (s[sep] == 'p' || s[sep] == 'k') return sep + 1 == s.size();
    return (s[sep] == 'x' || s[sep] == '.') && sep + 1 < s.size() &&
           s.find_first_not_of("0123456789", sep + 1) == std::string::npos;
}

struct ParameterLog {
    std::string text;
    unsigned nodes = 0;
    bool truncated = false;

    bool room() {
        if (nodes < 80 && text.size() < 2000) return true;
        truncated = true;
        return false;
    }

    void field(const std::string& key, const NodePtr& v, unsigned depth) {
        const bool valid = fieldName(key);
        text += valid ? key : "<invalid>";
        text += '=';
        const auto name = valid ? lower(key) : std::string{};
        if (!valid || privateField(name)) {
            ++nodes;
            if (v && v->type == NodeType::Str) {
                text += "str(redacted,len=" + std::to_string(v->str.size());
                if (name == "proxyurl") {
                    if (v->str.compare(0, 7, "http://") == 0) text += ",scheme=http";
                    if (v->str.compare(0, 8, "https://") == 0) text += ",scheme=https";
                }
                text += ')';
            } else if (v && v->type == NodeType::Data) text += "data(len=" + std::to_string(v->data.size()) + ")";
            else text += "redacted";
            return;
        }
        value(name, v, depth);
    }

    void value(const std::string& name, const NodePtr& v, unsigned depth) {
        ++nodes;
        if (!v) { text += "null"; return; }
        switch (v->type) {
        case NodeType::Dict:
        case NodeType::Array: {
            const bool dict = v->type == NodeType::Dict;
            const auto n = dict ? v->dict.size() : v->array.size();
            text += dict ? "dict(" : "array(";
            text += std::to_string(n);
            text += dict ? "){" : ")[";
            if (depth >= 6 && n) {
                text += "...";
                truncated = true;
            }
            for (size_t i = 0; depth < 6 && i < n && room(); ++i) {
                if (i) text += ',';
                if (dict) field(v->dict[i].first, v->dict[i].second, depth + 1);
                else value(name, v->array[i], depth + 1);
            }
            text += dict ? '}' : ']';
            break;
        }
        case NodeType::Str:
            if (knownValue(name, v->str)) text += "str(" + v->str + ")";
            else text += "str(redacted,len=" + std::to_string(v->str.size()) + ")";
            break;
        case NodeType::Data:
            text += "data(len=" + std::to_string(v->data.size());
            if (v->data.size() >= 8 && !std::memcmp(v->data.data(), "bplist00", 8)) text += ",bplist";
            text += ')';
            break;
        case NodeType::Uint:
            text += numericSetting(name) ? "uint(" + std::to_string(v->u) + ")" : "uint(redacted)";
            break;
        case NodeType::Int:
            text += numericSetting(name) ? "int(" + std::to_string(v->i) + ")" : "int(redacted)";
            break;
        case NodeType::Real: {
            if (!numericSetting(name)) { text += "real(redacted)"; break; }
            char number[48];
            std::snprintf(number, sizeof number, "real(%.12g)", v->r);
            text += std::isfinite(v->r) ? number : "real(nonfinite)";
            break;
        }
        case NodeType::Bool: text += v->b ? "bool(true)" : "bool(false)"; break;
        case NodeType::Null: text += "null"; break;
        }
    }
};
} // namespace

// Inspect the serialized reply, independently of the inputs to buildInfoPlist.
void ParkProtocol::logProfile(const std::vector<uint8_t>& body) {
    const auto root = parse(body.data(), body.size());
    if (!root || root->type != NodeType::Dict) {
        std::fputs("[ParkVideo] profile=invalid\n", stderr);
        return;
    }
    const core::iap2::WirelessTriggerConfig wireless;
    auto label = [&](const char* key, const char* expected) {
        const auto field = dictGet(root, key);
        return !field ? "absent" : strOf(field) == expected ? expected : "other";
    };
    const auto mask = uintOf(dictGet(root, "features"));
    const auto playback = dictGet(root, "videoPlaybackInfo");
    const auto ex = strOf(dictGet(playback, "featuresEx"));
    unsigned char bits[9]{};
    const bool valid = ex.size() == 12 && ex.find('=') == std::string::npos &&
        EVP_DecodeBlock(bits, reinterpret_cast<const unsigned char*>(ex.data()), 12) == 9;
    const auto display = arrGet(dictGet(root, "displays"), 0);
    auto caps = [](const NodePtr& n) {
        const auto value = dictGet(n, "playbackCapabilities");
        return int(value && value->type == NodeType::Dict);
    };
    std::fprintf(stderr, "[ParkVideo] profile=info model=%s manufacturer=%s sourceVersion=%s protovers=%s "
                 "iap2_model_match=%d features=0x%llx bit0=%d bit4=%d bit7=%d bit9=%d "
                 "ex_bit0=%d ex_bit64=%d root_caps=%d video_caps=%d width=%llu height=%llu bit35=%d bit49=%d ex_bit35=%d ex_bit49=%d\n",
                 label("model", wireless.model.c_str()), label("manufacturer", wireless.manufacturer.c_str()),
                 label("sourceVersion", core::airplay::kSourceVersion), label("protovers", core::airplay::kProtoVersion),
                 int(strOf(dictGet(root, "model")) == wireless.model), static_cast<unsigned long long>(mask),
                 int(mask & 1), int(mask >> 4 & 1), int(mask >> 7 & 1), int(mask >> 9 & 1),
                 valid ? bits[0] & 1 : -1, valid ? bits[8] & 1 : -1, caps(root), caps(playback),
                 static_cast<unsigned long long>(uintOf(dictGet(display, "widthPixels"))),
                 static_cast<unsigned long long>(uintOf(dictGet(display, "heightPixels"))),
                 int(mask >> 35 & 1), int(mask >> 49 & 1),
                 valid ? (bits[4] >> 3) & 1 : -1, valid ? (bits[6] >> 1) & 1 : -1);
}

// Strip address, query and fragment for logging only. Never route using this label.
void ParkProtocol::logRequest(const core::airplay::RtspRequest& req, bool fallback) {
    const char* method = "other";
    for (auto m : {"GET", "POST", "PUT", "HEAD", "DELETE", "SETUP", "TEARDOWN", "OPTIONS", "RECORD",
                   "PAUSE", "ANNOUNCE", "FLUSH", "GET_PARAMETER", "SET_PARAMETER", "PLAY"})
        if (req.method == m) method = m;
    std::string_view path(req.uri);
    path = path.substr(0, path.find('#'));
    const auto query = path.find('?');
    path = path.substr(0, query);
    const auto slash = path.rfind('/');
    if (slash != std::string_view::npos) path.remove_prefix(slash);
    const auto suffix = path.size() <= 16 ? lower(std::string(path)) : std::string{};
    const char* route = "other";
    for (auto r : {"/play", "/reverse", "/rate", "/scrub", "/playback-info", "/stop", "/action",
                   "/info", "/command", "/feedback", "/auth-setup", "/pair-setup", "/pair-verify", "*"})
        if (suffix == r) route = r;
    if (!fallback) {
        LOG_INFO("RTSP %s %s", method, route);
        return;
    }
    const char* protocol = "other";
    for (auto p : {"RTSP/1.0", "RTSP/2.0", "HTTP/1.0", "HTTP/1.1"})
        if (req.version == p) protocol = p;
    std::fprintf(stderr, "[ParkVideo] fallback=%s method=%s protocol=%s query=%d bytes=%zu result=empty_200\n",
                 route, method, protocol, int(query != std::string_view::npos), req.body.size());
}

void ParkProtocol::logParameters(const NodePtr& root, const char* stream, unsigned& count) {
    const auto command = strOf(dictGet(root, "type")); // Exact match checked by command().
    if (++count > 4) {
        if (count == 5) std::fprintf(stderr, "[ParkVideo] parameter_log=limited parameters=%s max_per_second=4\n",
                                     command.c_str());
        return;
    }
    ParameterLog out;
    if (!dictGet(root, "params")) out.text = "params=absent";
    for (const auto& entry : root->dict) {
        if (!out.room()) break;
        if (entry.first == "type") { ++out.nodes; continue; }
        if (!out.text.empty()) out.text += ' ';
        out.field(entry.first, entry.second, 0);
    }
    std::fprintf(stderr, "[ParkVideo] parameters=%s stream_id=%s %s truncated=%d\n",
                 command.c_str(), stream, out.text.c_str(), int(out.truncated));
}

} // namespace allplay
