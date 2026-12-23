#include "dlna_renderer.h"
#include "park_proxy.h"

#include <arpa/inet.h>
#include <expat.h>
#include <strings.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <utility>

namespace allplay {
namespace {
using Text = std::string_view;
constexpr Text avt = "AVTransport", rcs = "RenderingControl", cm = "ConnectionManager";
constexpr auto xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?>";
constexpr auto envelope = "http://schemas.xmlsoap.org/soap/envelope/";
constexpr auto sink =
    "http-get:*:video/mp4:*,http-get:*:video/quicktime:*,http-get:*:video/x-m4v:*,"
    "http-get:*:video/mpeg:*,http-get:*:video/mp2t:*,"
    "http-get:*:video/x-flv:*,http-get:*:video/flv:*,"
    "http-get:*:application/vnd.apple.mpegurl:*,http-get:*:application/x-mpegURL:*";

std::string urn(Text service) {
    return "urn:schemas-upnp-org:service:" + std::string(service) + ":1";
}

Text trim(Text value) {
    const auto start = value.find_first_not_of(" \t\r\n");
    if (start == Text::npos) return {};
    return value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
}

std::string escape(Text value) {
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out += c; break;
        }
    }
    return out;
}

std::string element(const std::string& name, Text value) {
    return "<" + name + ">" + escape(value) + "</" + name + ">";
}

// The SCPD and the SOAP dispatcher use the same list of actions and argument
// names. Each argument points to the corresponding UPnP state variable.
struct Argument { const char *name, *variable; };
struct Action {
    const char* name;
    std::initializer_list<Argument> inputs, outputs;
};
struct Variable {
    const char *name, *type;
    std::initializer_list<const char*> values = {};
    bool evented = false;
};
struct Service {
    Text name;
    std::initializer_list<Action> actions;
    std::initializer_list<Variable> variables;
};

constexpr Argument instance{"InstanceID", "A_ARG_TYPE_InstanceID"};
constexpr Argument channel{"Channel", "A_ARG_TYPE_Channel"};
const Service services[] = {
    {avt, {
        {"SetAVTransportURI", {instance, {"CurrentURI","AVTransportURI"},
            {"CurrentURIMetaData","AVTransportURIMetaData"}}, {}},
        {"SetNextAVTransportURI", {instance, {"NextURI","NextAVTransportURI"},
            {"NextURIMetaData","NextAVTransportURIMetaData"}}, {}},
        {"GetMediaInfo", {instance}, {{"NrTracks","NumberOfTracks"},
            {"MediaDuration","CurrentMediaDuration"}, {"CurrentURI","AVTransportURI"},
            {"CurrentURIMetaData","AVTransportURIMetaData"}, {"NextURI","NextAVTransportURI"},
            {"NextURIMetaData","NextAVTransportURIMetaData"}, {"PlayMedium","PlaybackStorageMedium"},
            {"RecordMedium","RecordStorageMedium"}, {"WriteStatus","RecordMediumWriteStatus"}}},
        {"GetTransportInfo", {instance}, {{"CurrentTransportState","TransportState"},
            {"CurrentTransportStatus","TransportStatus"}, {"CurrentSpeed","TransportPlaySpeed"}}},
        {"GetPositionInfo", {instance}, {{"Track","CurrentTrack"}, {"TrackDuration","CurrentTrackDuration"},
            {"TrackMetaData","CurrentTrackMetaData"}, {"TrackURI","CurrentTrackURI"},
            {"RelTime","RelativeTimePosition"}, {"AbsTime","AbsoluteTimePosition"},
            {"RelCount","RelativeCounterPosition"}, {"AbsCount","AbsoluteCounterPosition"}}},
        {"GetDeviceCapabilities", {instance}, {{"PlayMedia","PossiblePlaybackStorageMedia"},
            {"RecMedia","PossibleRecordStorageMedia"}, {"RecQualityModes","PossibleRecordQualityModes"}}},
        {"GetTransportSettings", {instance}, {{"PlayMode","CurrentPlayMode"},
            {"RecQualityMode","CurrentRecordQualityMode"}}},
        {"GetCurrentTransportActions", {instance}, {{"Actions","CurrentTransportActions"}}},
        {"Play", {instance, {"Speed","TransportPlaySpeed"}}, {}},
        {"Pause", {instance}, {}}, {"Stop", {instance}, {}},
        {"Seek", {instance, {"Unit","A_ARG_TYPE_SeekMode"}, {"Target","A_ARG_TYPE_SeekTarget"}}, {}},
        {"Next", {instance}, {}}, {"Previous", {instance}, {}},
        {"SetPlayMode", {instance, {"NewPlayMode","CurrentPlayMode"}}, {}}
    }, {
        {"LastChange","string",{},true}, {"A_ARG_TYPE_InstanceID","ui4"},
        {"TransportState","string",{"NO_MEDIA_PRESENT","STOPPED","PLAYING","TRANSITIONING","PAUSED_PLAYBACK"}},
        {"TransportStatus","string",{"OK","ERROR_OCCURRED"}}, {"TransportPlaySpeed","string",{"1"}},
        {"PlaybackStorageMedium","string",{"NONE","NETWORK"}}, {"RecordStorageMedium","string",{"NOT_IMPLEMENTED"}},
        {"PossiblePlaybackStorageMedia","string"}, {"PossibleRecordStorageMedia","string"},
        {"CurrentPlayMode","string",{"NORMAL"}}, {"RecordMediumWriteStatus","string",{"NOT_IMPLEMENTED"}},
        {"CurrentRecordQualityMode","string",{"NOT_IMPLEMENTED"}}, {"PossibleRecordQualityModes","string"},
        {"NumberOfTracks","ui4"}, {"CurrentTrack","ui4"}, {"CurrentTrackDuration","string"},
        {"CurrentMediaDuration","string"}, {"CurrentTrackMetaData","string"}, {"CurrentTrackURI","string"},
        {"AVTransportURI","string"}, {"AVTransportURIMetaData","string"}, {"NextAVTransportURI","string"},
        {"NextAVTransportURIMetaData","string"}, {"RelativeTimePosition","string"}, {"AbsoluteTimePosition","string"},
        {"RelativeCounterPosition","i4"}, {"AbsoluteCounterPosition","i4"}, {"CurrentTransportActions","string"},
        {"A_ARG_TYPE_SeekMode","string",{"REL_TIME","ABS_TIME"}}, {"A_ARG_TYPE_SeekTarget","string"}
    }},
    {rcs, {
        {"ListPresets", {instance}, {{"CurrentPresetNameList","PresetNameList"}}},
        {"SelectPreset", {instance, {"PresetName","A_ARG_TYPE_PresetName"}}, {}},
        {"GetVolume", {instance, channel}, {{"CurrentVolume","Volume"}}},
        {"SetVolume", {instance, channel, {"DesiredVolume","Volume"}}, {}},
        {"GetMute", {instance, channel}, {{"CurrentMute","Mute"}}},
        {"SetMute", {instance, channel, {"DesiredMute","Mute"}}, {}}
    }, {
        {"LastChange","string",{},true}, {"A_ARG_TYPE_InstanceID","ui4"}, {"A_ARG_TYPE_Channel","string",{"Master"}},
        {"PresetNameList","string"}, {"A_ARG_TYPE_PresetName","string",{"FactoryDefaults"}},
        {"Volume","ui2"}, {"Mute","boolean"}
    }},
    {cm, {
        {"GetProtocolInfo", {}, {{"Source","SourceProtocolInfo"}, {"Sink","SinkProtocolInfo"}}},
        {"GetCurrentConnectionIDs", {}, {{"ConnectionIDs","CurrentConnectionIDs"}}},
        {"GetCurrentConnectionInfo", {{"ConnectionID","A_ARG_TYPE_ConnectionID"}},
            {{"RcsID","A_ARG_TYPE_RcsID"}, {"AVTransportID","A_ARG_TYPE_AVTransportID"},
             {"ProtocolInfo","A_ARG_TYPE_ProtocolInfo"}, {"PeerConnectionManager","A_ARG_TYPE_ConnectionManager"},
             {"PeerConnectionID","A_ARG_TYPE_ConnectionID"}, {"Direction","A_ARG_TYPE_Direction"},
             {"Status","A_ARG_TYPE_ConnectionStatus"}}}
    }, {
        {"SourceProtocolInfo","string",{},true}, {"SinkProtocolInfo","string",{},true},
        {"CurrentConnectionIDs","string",{},true}, {"A_ARG_TYPE_ConnectionID","i4"},
        {"A_ARG_TYPE_RcsID","i4"}, {"A_ARG_TYPE_AVTransportID","i4"}, {"A_ARG_TYPE_ProtocolInfo","string"},
        {"A_ARG_TYPE_ConnectionManager","string"}, {"A_ARG_TYPE_Direction","string",{"Input","Output"}},
        {"A_ARG_TYPE_ConnectionStatus","string",{"OK","ContentFormatMismatch","InsufficientBandwidth","UnreliableChannel","Unknown"}}
    }}
};

std::string scpd(const Service& service) {
    std::string out = std::string(xml) + "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
        "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>";
    for (const auto& action : service.actions) {
        out += "<action>" + element("name", action.name) + "<argumentList>";
        auto append = [&](const Argument& arg, Text direction) {
            out += "<argument>" + element("name", arg.name) + element("direction", direction)
                + element("relatedStateVariable", arg.variable) + "</argument>";
        };
        for (const auto& arg : action.inputs) append(arg, "in");
        for (const auto& arg : action.outputs) append(arg, "out");
        out += "</argumentList></action>";
    }
    out += "</actionList><serviceStateTable>";
    for (const auto& var : service.variables) {
        out += var.evented ? "<stateVariable sendEvents=\"yes\">" : "<stateVariable sendEvents=\"no\">";
        out += element("name", var.name) + element("dataType", var.type);
        if (var.values.size()) {
            out += "<allowedValueList>";
            for (auto value : var.values) out += element("allowedValue", value);
            out += "</allowedValueList>";
        } else if (Text(var.name) == "Volume") {
            out += "<allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange>";
        }
        out += "</stateVariable>";
    }
    return out + "</serviceStateTable></scpd>";
}

std::string pathFor(Text name) { return "/dlna/" + std::string(name); }

std::string soapEnvelope(const std::string& content) {
    return std::string(xml) + "<s:Envelope xmlns:s=\"" + envelope +
        "\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>" +
        content + "</s:Body></s:Envelope>";
}

DlnaReply fault(unsigned number, Text description, const char* reason) {
    return {500, soapEnvelope("<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring>"
        "<detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">" +
        element("errorCode", std::to_string(number)) + element("errorDescription", description) +
        "</UPnPError></detail></s:Fault>"), reason, number};
}

// Some senders write unescaped query separators. Only try a repair after
// Expat fails *inside* a URI argument. Use the start offset reported by Expat,
// stop at the first markup and leave all entity references untouched.
std::string repairQuery(Text text, size_t start) {
    const auto end = text.find('<', start);
    if (end == Text::npos || end - start > 8192) return {};
    auto uri = text.substr(start, end - start);
    auto query = uri.find('?');
    if (query == Text::npos) return {};
    std::string result;
    size_t copied = 0;
    for (auto i = uri.find('&', query); i != Text::npos; i = uri.find('&', i + 1)) {
        auto key = uri.substr(i + 1);
        auto n = key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.~-%");
        if (!n || n == Text::npos || key[n] != '=') continue;
        result += text.substr(copied, start + i - copied);
        result += "&amp;";
        copied = start + i + 1;
    }
    if (copied) result += text.substr(copied);
    return result;
}

// A proprietary CurrentURI cannot be fetched. Recognize an explicit standard
// video resource supplied alongside it, never extract data from extensions.
bool publicResource(Text xmlText, std::string& alternative) {
    if (xmlText.empty() || xmlText.front() != '<' || xmlText.size() > 32768) return false;
    struct Probe {
        XML_Parser parser;
        unsigned depth = 0;
        bool item = false, res = false, found = false;
        std::string value, video;
        bool httpVideo = false;
    } probe{};
    auto p = probe.parser = XML_ParserCreateNS("UTF-8", '|');
    if (!p) return false;
    XML_SetUserData(p, &probe);
    XML_SetStartDoctypeDeclHandler(p, [](void* ptr, const char*, const char*, const char*, int) {
        XML_StopParser(static_cast<Probe*>(ptr)->parser, XML_FALSE);
    });
    XML_SetElementHandler(p, [](void* ptr, const char* tag, const char** attrs) {
        auto& q = *static_cast<Probe*>(ptr);
        Text local(tag);
        constexpr Text prefix = "urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/|";
        if (local.substr(0, prefix.size()) == prefix) local.remove_prefix(prefix.size());
        ++q.depth;
        if (q.depth > 12 || (q.depth == 1 && local != "DIDL-Lite"))
            XML_StopParser(q.parser, XML_FALSE);
        if (q.depth == 2) q.item = local == "item";
        q.res = q.depth == 3 && q.item && local == "res";
        q.httpVideo = false;
        if (q.res) {
            for (auto a = attrs; a && *a; a += 2) {
                if (Text(a[0]) != "protocolInfo") continue;
                Text info(a[1]);
                q.httpVideo = info.find("http-get:*:video/") == 0 ||
                    info.find("http-get:*:application/vnd.apple.mpegurl:") == 0 ||
                    info.find("http-get:*:application/x-mpegURL:") == 0;
            }
        }
        q.value.clear();
    }, [](void* ptr, const char*) {
        auto& q = *static_cast<Probe*>(ptr);
        if (q.res && q.video.empty()) {
            std::string url(trim(q.value));
            if (parkPublicUrl(url)) {
                q.found = true;
                if (q.httpVideo) q.video = std::move(url);
            }
        }
        q.res = false;
        --q.depth;
    });
    XML_SetCharacterDataHandler(p, [](void* ptr, const char* data, int n) {
        auto& q = *static_cast<Probe*>(ptr);
        if (q.res) q.value.append(data, n);
    });
    bool ok = XML_Parse(p, xmlText.data(), int(xmlText.size()), XML_TRUE) == XML_STATUS_OK;
    XML_ParserFree(p);
    if (ok) alternative = std::move(probe.video);
    return ok && probe.found;
}

// Accept SOAP 1.1 with arbitrary namespace prefixes. Keep escaped and CDATA
// metadata verbatim. Parse inline DIDL-Lite separately from SOAP arguments.
struct Request {
    XML_Parser parser = nullptr;
    std::string action, ns;
    std::map<std::string, std::string, std::less<>> args;
    std::string* value = nullptr;
    const char* error = "xml_parse";
    size_t uriStart = Text::npos, didlStart = 0;
    Text source;
    bool inlineResource = false;
    std::string inlineVideo;
    unsigned depth = 0;
    bool header = false, body = false, metadata = false, didl = false;

    void reject(const char* category = "xml_structure") {
        error = category;
        XML_StopParser(parser, XML_FALSE);
    }
    void start(Text name) {
        const auto sep = name.rfind('|');
        const auto space = sep == Text::npos ? Text{} : name.substr(0, sep);
        auto local = sep == Text::npos ? name : name.substr(sep + 1);
        if (++depth > 12 || local.size() > 80 || space.size() > 256) return reject("xml_limit");
        if (header) return;
        if (depth == 1) {
            if (space != envelope || local != "Envelope") reject();
        } else if (depth == 2) {
            if (space != envelope || body) return reject();
            if (local == "Header") header = true;
            else if (local == "Body") body = true;
            else reject();
        } else if (depth == 3) {
            if (!body || !action.empty()) return reject();
            action = local;
            ns = space;
        } else if (depth == 4) {
            if (args.size() >= 16) return reject("xml_limit");
            if (!space.empty() && space != ns && local.substr(0,2) != "X_" && local.substr(0,2) != "X-")
                return reject("namespace");
            // Canonicalize before checking duplicates, so mixed-case
            // spellings cannot replace an earlier URI or instance.
            for (Text canonical : {"CurrentURI", "CurrentURIMetaData", "NextURI",
                                   "NextURIMetaData", "InstanceID"}) {
                if (local.size() == canonical.size() &&
                    !strncasecmp(local.data(), canonical.data(), local.size())) {
                    local = canonical;
                    break;
                }
            }
            auto entry = args.try_emplace(std::string(local));
            if (!entry.second) return reject("duplicate_argument");
            value = &entry.first->second;
            metadata = local == "CurrentURIMetaData" || local == "NextURIMetaData";
            if ((local == "CurrentURI" && action == "SetAVTransportURI") ||
                (local == "NextURI" && action == "SetNextAVTransportURI")) {
                uriStart = size_t(XML_GetCurrentByteIndex(parser)) + size_t(XML_GetCurrentByteCount(parser));
            }
        } else if (depth == 5) {
            if (!metadata || didl || local != "DIDL-Lite" || !trim(*value).empty()) return reject();
            didl = true;
            didlStart = size_t(XML_GetCurrentByteIndex(parser));
            value->clear();
        } else if (!didl) reject();
    }
    bool parse(Text text, bool retry = true) {
        if (text.empty() || text.size() > 128 * 1024) {
            error = "xml_limit";
            return false;
        }
        source = text;
        parser = XML_ParserCreateNS("UTF-8", '|');
        if (!parser) return false;
        XML_SetUserData(parser, this);
        XML_SetStartDoctypeDeclHandler(parser, [](void* p, const char*, const char*, const char*, int) {
            static_cast<Request*>(p)->reject("xml_dtd");
        });
        XML_SetElementHandler(parser, [](void* p, const char* tag, const char**) {
            static_cast<Request*>(p)->start(tag);
        }, [](void* p, const char*) {
            auto& r = *static_cast<Request*>(p);
            if (r.depth == 2) r.header = false;
            if (r.depth == 5 && r.didl) {
                const auto end = XML_GetCurrentByteIndex(r.parser) + XML_GetCurrentByteCount(r.parser);
                r.inlineResource = publicResource(r.source.substr(r.didlStart, size_t(end) - r.didlStart),
                                                  r.inlineVideo);
            }
            if (r.depth == 4) {
                r.value = nullptr;
                r.metadata = r.didl = false;
                r.uriStart = Text::npos;
            }
            --r.depth;
        });
        XML_SetCharacterDataHandler(parser, [](void* p, const char* data, int n) {
            auto& r = *static_cast<Request*>(p);
            if (r.header || (r.didl && r.depth > 4)) return;
            if (r.value && !r.didl) {
                if (r.value->size() + n > 32768) return r.reject("xml_limit");
                r.value->append(data, n);
            } else if (!trim({data, size_t(n)}).empty()) r.reject();
        });
        bool ok = XML_Parse(parser, text.data(), int(text.size()), XML_TRUE) == XML_STATUS_OK;
        const auto code = XML_GetErrorCode(parser);
        XML_ParserFree(parser);
        source = {};
        if (retry && code == XML_ERROR_INVALID_TOKEN && depth == 4 && uriStart < text.size()) {
            const auto fixed = repairQuery(text, uriStart);
            if (!fixed.empty()) {
                *this = Request{};
                return parse(fixed, false);
            }
        }
        return ok && body && !action.empty();
    }
    Text get(Text key) const {
        const auto it = args.find(key);
        return it == args.end() ? Text{} : trim(it->second);
    }
};

bool number(Text s, unsigned& result) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), result);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

// Explain a rejection using a fixed category only. These hints never grant
// access. parkPublicUrl and parkPhoneMedia perform all authorization.
const char* rejectedUri(const std::string& uri, const std::string& phone) {
    if (uri.size() > 8192) return "uri_length";
    constexpr Text projection = "bilibili://projection";
    if (uri.compare(0, projection.size(), projection) == 0 &&
        (uri.size() == projection.size() || uri.find_first_of("/?#", projection.size()) == projection.size()))
        return "bili_projection";
    const bool tls = !strncasecmp(uri.c_str(), "https://", 8);
    if (!tls && strncasecmp(uri.c_str(), "http://", 7)) return "non_http";
    if (uri.find_first_of(" \t\r\n\\") != uri.npos) return "other";
    auto authority = uri.substr(tls ? 8 : 7);
    authority = authority.substr(0, authority.find_first_of("/?#"));
    if (authority.empty() || authority.find('@') != authority.npos) return "other";
    auto colon = authority.rfind(':');
    if (authority.front() == '[' && colon < authority.find(']')) colon = authority.npos;
    auto host = authority.substr(0, colon);
    unsigned port = 0;
    const bool validPort = colon != authority.npos &&
        number(Text(authority).substr(colon + 1), port) && port > 0 && port <= 65535;
    if (host == phone && !phone.empty()) return !validPort || port < 1024 ? "port" : "other";
    in_addr addr{};
    if (inet_pton(AF_INET, host.c_str(), &addr) == 1 && !parkPublicIp(addr)) {
        const auto ip = ntohl(addr.s_addr);
        if (!phone.empty() && ((ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8))
            return "paired_ip_wrong";
        return "network";
    }
    if (colon != authority.npos && (!validPort || port != (tls ? 443u : 80u))) return "port";
    if (host.find('.') == host.npos || host.back() == ']') return "network";
    for (Text suffix : {".local", ".internal", ".localhost", ".localdomain", ".lan", ".home.arpa"})
        if (host.size() >= suffix.size() &&
            !strncasecmp(host.data() + host.size() - suffix.size(), suffix.data(), suffix.size()))
            return "network";
    return "other";
}

bool parseTime(Text text, double& seconds) {
    const auto colon = text.find(':');
    unsigned h, m, s;
    if (colon == Text::npos || !number(text.substr(0, colon), h) || h > 168) return false;
    text.remove_prefix(colon + 1);
    if (text.size() < 5 || text[2] != ':' || !number(text.substr(0, 2), m) || m > 59 ||
        !number(text.substr(3, 2), s) || s > 59) return false;
    seconds = h * 3600 + m * 60 + s;
    if (text.size() > 5) {
        if (text[5] != '.' || text.size() < 7 || text.size() > 15) return false;
        double scale = 1;
        for (char c : text.substr(6)) {
            if (c < '0' || c > '9') return false;
            scale *= 0.1;
            seconds += (c - '0') * scale;
        }
    }
    return seconds <= 7 * 86400;
}

std::string clockTime(double seconds) {
    const unsigned t = seconds >= 0 && seconds <= 7 * 86400 ? unsigned(seconds) : 0;
    char value[24];
    std::snprintf(value, sizeof(value), "%02u:%02u:%02u", t / 3600, t / 60 % 60, t % 60);
    return value;
}
} // namespace

DlnaRenderer::DlnaRenderer(ParkVideo& video, std::string phoneIP, std::string localIP)
    : video_(video), phoneIP_(std::move(phoneIP)), localIP_(std::move(localIP)) {}

std::string_view DlnaRenderer::service(Text path) {
    for (const auto& s : services) {
        auto base = pathFor(s.name);
        if (path == base + ".xml" || path == base + "/control" || path == base + "/event")
            return s.name;
    }
    return {};
}

std::string DlnaRenderer::description(Text path, Text uuid, Text name) const {
    if (path != "/description.xml" && path != "/dlna/device.xml") {
        for (const auto& s : services)
            if (path == pathFor(s.name) + ".xml") return scpd(s);
        return {};
    }
    std::string out = std::string(xml) +
        "<root xmlns=\"urn:schemas-upnp-org:device-1-0\" xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">"
        "<specVersion><major>1</major><minor>0</minor></specVersion><device>"
        "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>" + element("friendlyName",name) +
        "<manufacturer>AllPlay</manufacturer><modelDescription>AllPlay Media Renderer</modelDescription>"
        "<modelName>AllPlay</modelName><modelNumber>1</modelNumber><UDN>uuid:" + escape(uuid) +
        "</UDN><dlna:X_DLNADOC>DMR-1.50</dlna:X_DLNADOC><serviceList>";
    for (const auto& s : services) {
        const auto base = pathFor(s.name);
        out += "<service>" + element("serviceType", urn(s.name)) +
            element("serviceId", "urn:upnp-org:serviceId:" + std::string(s.name)) +
            element("SCPDURL", base + ".xml") + element("controlURL", base + "/control") +
            element("eventSubURL", base + "/event") + "</service>";
    }
    return out + "</serviceList></device></root>";
}

void DlnaRenderer::stop() {
    if (state_.active || state_.error) video_.stop();
    state_ = {};
}

void DlnaRenderer::clear() {
    stop();
    current_ = next_ = {};
}

bool DlnaRenderer::play() {
    if (!video_.allowed()) {
        clear();
        return false;
    }
    if (current_.uri.empty()) return false;
    if (!state_.active) {
        const bool loaded = current_.resources
            ? video_.loadWithResources(current_.uri, state_.position, current_.resources)
            : video_.load(current_.uri, state_.position);
        if (!loaded) {
            clear();
            return false;
        }
        video_.volume(volume_);
        video_.mute(muted_);
    }
    video_.play(true);
    state_ = video_.state();
    if (!video_.allowed() || (!state_.active && !state_.error)) clear();
    return state_.active;
}

bool DlnaRenderer::advance() {
    if (next_.uri.empty()) return false;
    const bool resume = state_.playWhenReady;
    stop();
    current_ = std::exchange(next_, {});
    return !resume || play();
}

void DlnaRenderer::tick() {
    if (!video_.allowed()) {
        clear();
        return;
    }
    if (!state_.active) return;
    const auto latest = video_.state();
    if (latest.active) {
        state_ = latest;
        volume_ = latest.volume;
        muted_ = latest.muted;
    } else if (latest.error) {
        state_ = latest;
        state_.position = 0;
    } else if (latest.duration > 0 && latest.position >= latest.duration) {
        // Only an actual end-of-media may advance automatically. The player
        // resets the entire state on revocation, local close or route change.
        if (!advance()) stop();
    } else {
        clear();
    }
}

std::string DlnaRenderer::transport() const {
    if (current_.uri.empty()) return "NO_MEDIA_PRESENT";
    if (!state_.active) return "STOPPED";
    if (!state_.playWhenReady) return "PAUSED_PLAYBACK";
    return state_.playing ? "PLAYING" : "TRANSITIONING";
}

std::string DlnaRenderer::actions() const {
    if (current_.uri.empty()) return {};
    std::string result = state_.active && state_.playWhenReady ? "Pause" : "Play";
    result += ",Stop,Seek,Previous";
    if (!next_.uri.empty()) result += ",Next";
    return result;
}

DlnaReply DlnaRenderer::soap(Text path, Text header, Text body) {
    tick();
    const auto name = service(path);
    const auto invalid = [](const char* why = "argument") { return fault(402, "Invalid Args", why); };
    const auto unavailable = [](const char* why) { return fault(701, "Transition not available", why); };
    if (name.empty() || path != pathFor(name) + "/control") return fault(401, "Invalid Action", "action");
    Request req;
    if (!req.parse(body)) return invalid(req.error);
    header = trim(header);
    if (header.size() >= 2 && header.front() == '"' && header.back() == '"')
        header = header.substr(1, header.size() - 2);
    const auto& a = req.action;
    const auto ns = urn(name);
    if (!req.ns.empty() && req.ns != ns) return fault(401, "Invalid Action", "namespace");
    if ((!header.empty() || req.ns.empty()) && header != ns + "#" + a)
        return fault(401, "Invalid Action", "action_header");
    const Action* action = nullptr;
    for (const auto& s : services)
        if (s.name == name)
            for (const auto& x : s.actions)
                if (x.name == a) action = &x;
    if (!action) return fault(401, "Invalid Action", "action");
    // Mobile control points sometimes include extra playback hints without
    // an X_ prefix. Only consume the URI and metadata defined for the action.
    // In particular, never forward arbitrary header or cookie arguments.
    const bool setUri = name == avt && (a == "SetAVTransportURI" || a == "SetNextAVTransportURI");
    for (const auto& arg : req.args) {
        if (setUri || arg.first.compare(0,2,"X_") == 0 || arg.first.compare(0,2,"X-") == 0) continue;
        if (std::none_of(action->inputs.begin(), action->inputs.end(),
                         [&](const Argument& input) { return arg.first == input.name; })) return invalid();
    }
    unsigned instanceID;
    if (req.args.count("InstanceID") && (!number(req.get("InstanceID"), instanceID) || instanceID))
        return name == avt ? fault(718, "Invalid InstanceID", "instance") : fault(702, "Invalid InstanceID", "instance");
    auto reply = [&](std::initializer_list<Text> values = {}) -> DlnaReply {
        if (values.size() != action->outputs.size()) return fault(501, "Action Failed", "internal");
        std::string out = "<u:" + a + "Response xmlns:u=\"" + ns + "\">";
        auto it = action->outputs.begin();
        for (auto value : values) out += element((it++)->name, value);
        return {200, soapEnvelope(out + "</u:" + a + "Response>")};
    };
    if (name == cm) {
        if (a == "GetProtocolInfo") return reply({"", sink});
        if (a == "GetCurrentConnectionIDs") return reply({"0"});
        if (req.get("ConnectionID") != "0") return fault(706, "Invalid Connection Reference", "connection");
        return reply({"0","0","","","-1","Input","OK"});
    }
    if (name == rcs) {
        if (req.args.count("Channel") && req.get("Channel") != "Master") return invalid();
        if (a == "ListPresets") return reply({"FactoryDefaults"});
        if (a == "GetVolume") return reply({std::to_string(volume_)});
        if (a == "GetMute") return reply({muted_ ? "1" : "0"});
        if (!video_.allowed()) return fault(501, "Action Failed", "permission");
        if (a == "SelectPreset") {
            if (req.get("PresetName") != "FactoryDefaults") return invalid();
            volume_ = 100;
            muted_ = false;
        } else if (a == "SetVolume") {
            unsigned volume;
            if (!number(req.get("DesiredVolume"), volume) || volume > 100) return invalid();
            volume_ = volume;
        } else if (a == "SetMute") {
            auto mute = req.get("DesiredMute");
            if (mute == "1" || mute == "true" || mute == "yes") muted_ = true;
            else if (mute == "0" || mute == "false" || mute == "no") muted_ = false;
            else return invalid();
        }
        if (state_.active) {
            video_.volume(volume_);
            video_.mute(muted_);
        }
        return reply();
    }

    const bool empty = current_.uri.empty();
    auto tracks = empty ? "0" : "1";
    if (a == "GetTransportInfo") return reply({transport(), state_.error ? "ERROR_OCCURRED" : "OK","1"});
    if (a == "GetMediaInfo")
        return reply({tracks, clockTime(state_.duration), current_.uri, current_.metadata,
                      next_.uri, next_.metadata, empty ? "NONE" : "NETWORK", "NOT_IMPLEMENTED","NOT_IMPLEMENTED"});
    if (a == "GetPositionInfo") {
        auto position = clockTime(state_.position);
        return reply({tracks, clockTime(state_.duration), current_.metadata, current_.uri, position,
                      position,"-2147483647","-2147483647"});
    }
    if (a == "GetTransportSettings") return reply({"NORMAL","NOT_IMPLEMENTED"});
    if (a == "GetDeviceCapabilities") return reply({"NETWORK","NOT_IMPLEMENTED","NOT_IMPLEMENTED"});
    if (a == "GetCurrentTransportActions") return reply({actions()});
    if (a == "SetPlayMode")
        return req.get("NewPlayMode") == "NORMAL" ? reply() : fault(712, "Play mode not supported", "mode");
    if (a == "Stop") {
        stop();
        return reply();
    }
    if (!video_.allowed()) return unavailable("permission");
    if (setUri) {
        const bool next = a == "SetNextAVTransportURI";
        const auto key = next ? "NextURI" : "CurrentURI";
        auto metadata = req.get(next ? "NextURIMetaData" : "CurrentURIMetaData");
        if (!req.args.count(key)) {
            auto result = invalid("missing_uri");
            result.publicDidlResource = req.inlineResource || publicResource(metadata, req.inlineVideo);
            return result;
        }
        if (next && empty) return unavailable("no_media");
        Item item;
        item.uri = req.get(key);
        if (!item.uri.empty()) {
            if (!parkPublicUrl(item.uri)) {
                item.resources = parkPhoneMedia(item.uri, phoneIP_, localIP_);
                if (!item.resources) {
                    const auto* reason = rejectedUri(item.uri, phoneIP_);
                    const bool present = req.inlineResource || publicResource(metadata, req.inlineVideo);
                    if (Text(reason) != "bili_projection" || req.inlineVideo.empty()) {
                        auto result = fault(714, "Illegal MIME-Type", reason);
                        result.publicDidlResource = present;
                        return result;
                    }
                    item.uri = std::move(req.inlineVideo);
                }
            }
            item.metadata = metadata;
        }
        // Setting the URI stages media only. Play is the sole initial load,
        // allowing seek-before-play without exposing a frame or starting audio.
        if (next) next_ = std::move(item);
        else {
            clear();
            current_ = std::move(item);
        }
        if (!video_.allowed()) {
            clear();
            return unavailable("permission");
        }
        return reply();
    }
    if (empty) return unavailable("no_media");
    if (a == "Play") {
        if (req.args.count("Speed") && req.get("Speed") != "1")
            return fault(717, "Play speed not supported", "speed");
        return play() ? reply() : unavailable("player");
    }
    if (a == "Pause") {
        if (!state_.active) return unavailable("inactive");
        video_.play(false);
        tick();
        return reply();
    }
    if (a == "Next") return advance() ? reply() : unavailable("next");
    if (a == "Seek" || a == "Previous") {
        double target = 0;
        if (a == "Seek") {
            auto unit = req.get("Unit");
            if (unit != "REL_TIME" && unit != "ABS_TIME") return fault(710, "Seek mode not supported", "seek_mode");
            if (!parseTime(req.get("Target"), target) || (state_.duration > 0 && target > state_.duration))
                return fault(711, "Illegal seek target", "seek_target");
        }
        if (state_.active) video_.seek(target);
        state_.position = target;
        return reply();
    }
    return fault(401, "Invalid Action", "action");
}

std::string DlnaRenderer::event(Text path) {
    tick();
    const auto name = service(path);
    if (name.empty() || path != pathFor(name) + "/event") return {};
    std::string out = std::string(xml) + "<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">";
    auto property = [&](const std::string& tag, Text value) {
        out += "<e:property>" + element(tag, value) + "</e:property>";
    };
    if (name == cm) {
        property("SourceProtocolInfo", "");
        property("SinkProtocolInfo", sink);
        property("CurrentConnectionIDs", "0");
    } else {
        std::string change = "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/";
        change += name == avt ? "AVT/" : "RCS/";
        change += "\"><InstanceID val=\"0\">";
        auto entry = [&](const std::string& key, Text val, bool master = false) {
            change += "<" + key + (master ? " channel=\"Master\"" : "") + " val=\"" + escape(val) + "\"/>";
        };
        if (name == rcs) {
            entry("PresetNameList","FactoryDefaults");
            entry("Volume",std::to_string(volume_),true);
            entry("Mute",muted_ ? "1" : "0",true);
        } else {
            const auto tracks = current_.uri.empty() ? "0" : "1";
            entry("TransportState",transport());
            entry("TransportStatus",state_.error ? "ERROR_OCCURRED" : "OK");
            entry("TransportPlaySpeed","1");
            entry("CurrentPlayMode","NORMAL");
            entry("PlaybackStorageMedium",current_.uri.empty() ? "NONE" : "NETWORK");
            entry("NumberOfTracks",tracks);
            entry("CurrentTrack",tracks);
            entry("CurrentTrackDuration",clockTime(state_.duration));
            entry("CurrentMediaDuration",clockTime(state_.duration));
            entry("CurrentTrackURI",current_.uri);
            entry("CurrentTrackMetaData",current_.metadata);
            entry("AVTransportURI",current_.uri);
            entry("AVTransportURIMetaData",current_.metadata);
            entry("NextAVTransportURI",next_.uri);
            entry("NextAVTransportURIMetaData",next_.metadata);
            entry("CurrentTransportActions",actions());
        }
        property("LastChange", change + "</InstanceID></Event>");
    }
    return out + "</e:propertyset>";
}
} // namespace allplay
