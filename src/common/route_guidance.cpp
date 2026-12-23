#include "route_guidance.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>
#include <sstream>
#include <string_view>
#include <utility>

namespace allplay {
namespace {
using namespace core::iap2;
using Fields = std::vector<Param>;
std::atomic<unsigned> serial{0};

uint64_t number(const Param& p)
{
    uint64_t value = 0;
    for (uint8_t b : p.payload) value = (value << 8) | b;
    return value;
}

std::string value(const Fields& fields, uint16_t id)
{
    const auto* p = findParam(fields, id);
    return p ? std::to_string(number(*p)) : "-";
}

std::string_view textOf(const Param& p)
{
    const auto& b = p.payload;
    if (b.empty()) return {};
    return {reinterpret_cast<const char*>(b.data()), b.size() - (b.back() == 0)};
}

std::string bytesOf(const Fields& fields, uint16_t id)
{
    const auto* p = findParam(fields, id);
    return p ? std::to_string(textOf(*p).size()) : "-";
}

const char* appName(const Param* p)
{
    if (!p) return "-";
    const auto name = textOf(*p);
    if (name.find("高德") != name.npos || name.find("AMap") != name.npos ||
        name.find("AutoNavi") != name.npos || name.find("Gaode") != name.npos) return "AMap";
    if (name == "Apple Maps" || name == "Maps" || name == "地图" || name == "Apple地图") return "Maps";
    if (name.find("百度") != name.npos) return "Baidu";
    return name.empty() ? "empty" : "other";
}

// Validate the entire message before changing counters or the current plan.
// Scalar widths are big-endian. Unknown extensions remain opaque.
uint16_t lastKnown(uint16_t msg)
{
    if (msg == RouteGuidance::state) return 20;
    if (msg == RouteGuidance::maneuver) return 13;
    return 3;
}

bool valid(uint16_t msg, const Fields& fields)
{
    if (fields.empty() || fields.size() > 512) return false;
    uint32_t present = 0;
    for (const auto& p : fields) {
        const auto id = p.id;
        const auto n = p.payload.size();
        if (id < 32) {
            const auto bit = uint32_t(1) << id;
            const bool repeated = (msg == RouteGuidance::maneuver && id == 10) ||
                                  (msg == RouteGuidance::lanes && id == 2);
            if ((present & bit) && !repeated && id <= lastKnown(msg)) return false;
            present |= bit;
        }
        if (id == 0) {
            if (n != 2 || paramU16(p) != RouteGuidance::component) return false;
        } else if (msg == RouteGuidance::state) {
            switch (id) {
            case 1: case 2: case 9: case 12: case 15: case 18: case 20:
                if (n != 1) return false;
                break;
            case 5: case 6: if (n != 8 && n != 4) return false; break;
            case 7: case 10: if (n != 4) return false; break;
            case 13: if (n % 2) return false; break;
            case 14: case 16: case 17: if (n != 2) return false; break;
            }
        } else if (msg == RouteGuidance::maneuver) {
            switch (id) {
            case 1: case 11: if (n != 2) return false; break;
            case 3: case 7: case 8: case 9: if (n != 1) return false; break;
            case 5: if (n != 4) return false; break;
            case 10: if (n % 2) return false; break;
            }
        } else {
            if (id == 1 && n != 2) return false;
            if (id == 2) {
                Fields nested;
                if (!parseParams(p.payload.data(), n, &nested)) return false;
            }
        }
    }
    // Some peers omit the component in delta updates. Never mix an explicit
    // foreign component with ours. Index-only frames cannot prove a turn.
    return msg == RouteGuidance::state ? (present & ~1u) != 0 :
           (present & 2u) && fields.size() > (present & 1u ? 2u : 1u);
}

std::string cursor(const Param* p)
{
    if (!p) return "-";
    std::string out;
    for (size_t i = 0; i < p->payload.size(); i += 2) {
        if (i) out += ',';
        out += std::to_string(((uint16_t(p->payload[i]) << 8) | p->payload[i+1]));
    }
    return out.empty() ? "empty" : out;
}

std::string hexBytes(const std::vector<uint8_t>& bytes)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

// Quote one UTF-8 string on one log line. Invalid encodings stay lossless in hex.
std::string quotedText(std::string_view s)
{
    std::string out = "\"";
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<uint8_t>(s[i++]);
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 32 || c == 127) {
                char escape[7];
                std::snprintf(escape, sizeof escape, "\\u%04x", unsigned(c));
                out += escape;
            } else if (c < 128) {
                out += char(c);
            } else {
                if (c < 0xc2 || c > 0xf4) return {};
                const unsigned n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
                if (s.size() - i < n) return {};
                const auto b = static_cast<uint8_t>(s[i]);
                if ((c == 0xe0 && b < 0xa0) || (c == 0xed && b >= 0xa0) ||
                    (c == 0xf0 && b < 0x90) || (c == 0xf4 && b >= 0x90)) return {};
                for (unsigned j = 0; j < n; ++j)
                    if ((s[i+j] & 0xc0) != 0x80) return {};
                out.append(s.data() + i - 1, n + 1);
                i += n;
            }
        }
    }
    return out + '"';
}

enum class Format { Scalar, Text, List, Angles, Signed, Group, Unknown };

struct FieldSpec {
    const char* name;
    Format kind = Format::Scalar;
};

FieldSpec fieldSpec(uint16_t msg, uint16_t id)
{
    static constexpr FieldSpec states[] = {
        {"component"}, {"state"}, {"maneuver_state"}, {"current_road", Format::Text},
        {"destination", Format::Text}, {"eta"}, {"remaining_s"}, {"remaining_m"},
        {"remaining_display", Format::Text}, {"remaining_units"}, {"next_m"},
        {"next_display", Format::Text}, {"next_units"}, {"current", Format::List},
        {"total"}, {"visible"}, {"lane_index"}, {"lane_total"}, {"lane_shown"},
        {"source", Format::Text}, {"supports"}, {"timezone_minutes", Format::Signed},
        {"charging_info"}, {"charging_station", Format::Group}, {"arrival_battery"},
        {"departure_battery"}, {"completed_battery"}
    };
    static constexpr FieldSpec turns[] = {
        {"component"}, {"index"}, {"instruction", Format::Text}, {"type"},
        {"after_road", Format::Text}, {"leg_m"}, {"leg_display", Format::Text},
        {"leg_units"}, {"driving_side"}, {"junction"}, {"angles", Format::Angles},
        {"exit_angle", Format::Signed}, {"lane_index"}, {"exit_info", Format::Text}
    };
    static constexpr FieldSpec lanes[] = {
        {"component"}, {"index"}, {"lane", Format::Group}, {"description", Format::Text}
    };
    if (msg == RouteGuidance::state && id < std::size(states)) return states[id];
    if (msg == RouteGuidance::maneuver && id < std::size(turns)) return turns[id];
    if (msg == RouteGuidance::lanes && id < std::size(lanes)) return lanes[id];
    return {nullptr, Format::Unknown};
}

void dumpFields(const Fields& fields, uint16_t msg, const std::string& label,
                const RouteGuidance::Sink& writeLine, const std::string& parent = {}, unsigned depth = 0)
{
    for (size_t i = 0; i < fields.size(); ++i) {
        const auto& p = fields[i];
        const auto& b = p.payload;
        const auto path = parent + std::to_string(i);
        const auto [name, kind] = fieldSpec(depth ? 0 : msg, p.id);
        std::ostringstream line;
        line << label << " path=" << path << " id=" << p.id << " len=" << b.size()
             << " hex=" << hexBytes(b);
        Fields children;
        // Always keep the complete parent bytes, even if the nested table is
        // unknown, malformed or more deeply nested than the diagnostic decoder.
        const bool group = (kind == Format::Group || kind == Format::Unknown) && depth < 8 &&
            b.size() >= 4 && parseParams(b.data(), b.size(), &children);
        if (group) {
            line << " children=" << children.size();
        } else if (kind == Format::Text || (kind == Format::Unknown && !b.empty() &&
                   (b.back() == 0 || std::all_of(b.begin(), b.end(), [](uint8_t c) { return c >= 32; })))) {
            const auto text = quotedText(textOf(p));
            if (!text.empty()) line << " text=" << text;
        } else if ((kind == Format::List || kind == Format::Angles) && b.size() % 2 == 0) {
            line << " values=[";
            for (size_t j = 0; j < b.size(); j += 2) {
                const auto v = uint16_t((b[j] << 8) | b[j+1]);
                if (j) line << ',';
                line << (kind == Format::Angles ? int(int16_t(v)) : int(v));
            }
            line << ']';
        } else if (kind == Format::Signed && b.size() == 2) {
            line << " value=" << int16_t(paramU16(p));
        } else if (kind == Format::Scalar && !b.empty() && b.size() <= 8) {
            line << " value=" << number(p);
        }
        if (name) line << " name=" << name;
        writeLine(line.str());
        if (group) dumpFields(children, msg, label, writeLine, path + ".", depth + 1);
    }
}

} // namespace

core::iap2::Params RouteGuidance::display()
{
    core::iap2::Params p;
    p.u16(0, component).str(1, "RouteGuidance").u16(2, 256).u16(3, 256)
     .u16(4, 256).u16(5, 512).u16(6, capacity).u16(7, 256).u16(8, 8);
    return p;
}

core::iap2::Params RouteGuidance::request()
{
    core::iap2::Params p;
    p.u16(0, component).voidv(1).voidv(2).voidv(3);
    return p;
}

RouteGuidance::RouteGuidance(bool projection, Sink sink)
    : projection_(projection), sink_(std::move(sink)), session_(++serial) {}

std::string RouteGuidance::prefix(uint64_t now) const
{
    return std::string("[RGI] link=") + (projection_ ? "projection" : "bt") +
        " sid=" + std::to_string(session_) + " ms=" + std::to_string(now) + " ";
}

void RouteGuidance::emit(uint64_t now, const std::string& message)
{
    if (sink_) sink_(prefix(now) + message);
}

void RouteGuidance::trace(uint16_t id, const std::vector<uint8_t>& body, const Fields& fields,
                          bool parsed, uint64_t now)
{
    const auto seq = ++sequence_;
    const std::string header = prefix(now);
    auto writeLine = [&](const std::string& line) { sink_(header + line); };
    std::ostringstream tag;
    tag << "0x" << std::hex << id << std::dec << " seq=" << seq;
    std::string frame = "frame=" + tag.str() + " bytes=" + std::to_string(body.size()) +
        " fields=" + std::to_string(fields.size()) + " parsed=" + (parsed ? "1" : "0");
    if (!parsed) frame += " raw_hex=" + hexBytes(body);
    writeLine(frame);
    dumpFields(fields, id, "tlv=" + tag.str(), writeLine);
}

void RouteGuidance::reset(uint64_t now, bool enabled)
{
    if (subscribed_) finish(now);
    if (!sink_) return;
    updates_ = turns_ = lanes_ = bad_ = extensions_ = 0;
    burst_ = compared_ = changed_ = repeats_ = skipped_ = 0;
    quiet_ = pending_ = false;
    state_.reset(); count_.reset(); destination_.reset(); source_.reset();
    seen_.clear(); previous_.clear();
    amap_ = false;
    sequence_ = 0;
    emit(now, enabled ? "offer component=" + std::to_string(component) + " capacity=" +
                        std::to_string(capacity) : "fallback guidance=off");
}

void RouteGuidance::waiting(uint64_t now, bool identified)
{
    emit(now, identified ? "waiting=authentication" : "waiting=identification");
}

void RouteGuidance::subscribed(uint64_t now)
{
    subscribed_ = true;
    if (!sink_) return;
    startMs_ = now;
    emit(now, "subscribe tx=0x5200 component=42");
}

std::string RouteGuidance::coverage() const
{
    const bool complete = count_ && *count_ && seen_.size() == *count_ &&
                          seen_.begin()->first == 0 && seen_.rbegin()->first == *count_ - 1;
    return "burst=" + std::to_string(burst_) + " indices=" + std::to_string(seen_.size()) +
           "/" + (count_ ? std::to_string(*count_) : "?") +
           " all_indices=" + (complete ? "1" : "0") + " compared=" + std::to_string(compared_) +
           " changed=" + std::to_string(changed_) +
           " repeats=" + std::to_string(repeats_) + " skipped=" + std::to_string(skipped_);
}

void RouteGuidance::summary(uint64_t now, const char* reason)
{
    if (!pending_) return;
    emit(now, std::string("turn_summary reason=") + reason + " " + coverage());
    pending_ = false;
}

void RouteGuidance::boundary(uint64_t now, const char* reason)
{
    summary(now, reason);
    if (!seen_.empty()) {
        previous_ = std::move(seen_);
        seen_.clear();
    }
    compared_ = changed_ = repeats_ = skipped_ = 0;
}

void RouteGuidance::update(const Fields& f, uint64_t now)
{
    const auto* app = findParam(f, 19);
    const auto* dest = findParam(f, 4);
    const auto* count = findParam(f, 14);
    const auto* state = findParam(f, 1);
    auto different = [](const Param* p, std::optional<size_t>& last) {
        if (!p) return false;
        auto key = std::hash<std::string_view>{}(textOf(*p));
        const bool changed = last && key != *last;
        last = key;
        return changed;
    };
    const bool newSource = different(app, source_);
    const bool newDest = different(dest, destination_);
    const bool rerouting = state && paramU8(*state) == 5 && state_ != 5;
    const bool idle = state && paramU8(*state) == 0 && state_ != 0;
    // A nonzero total may follow a burst (even after a transient zero reset).
    const bool countChanged = count && count_ && *count_ && *count_ != paramU16(*count);
    const char* reason = rerouting ? "state5" : idle ? "state0" : newSource ? "source" :
                         newDest ? "destination" : countChanged ? "count" : nullptr;
    if (reason) {
        boundary(now, reason);
        count_.reset();
        if (newSource || idle) previous_.clear();
        emit(now, std::string("boundary reason=") + reason);
    }
    if (state) state_ = paramU8(*state);
    if (count) count_ = paramU16(*count);
    ++updates_;
    std::ostringstream line;
    line << "rx=0x5201 app=" << appName(app) << " supports=" << value(f,20)
         << " state=" << value(f,1) << " maneuver_state=" << value(f,2)
         << " current=" << cursor(findParam(f,13)) << " total=" << value(f,14)
         << " visible=" << value(f,15);
    line << " remaining_m=" << value(f,7) << " remaining_s=" << value(f,6)
         << " next_m=" << value(f,10) << " road_bytes=" << bytesOf(f,3)
         << " dest_bytes=" << bytesOf(f,4) << " lane=" << value(f,16)
         << "/" << value(f,17) << " lane_shown=" << value(f,18) << " " << coverage();
    emit(now, line.str());
}

void RouteGuidance::turn(const Fields& f, uint64_t now)
{
    const auto idx = paramU16(*findParam(f,1));
    // A different instruction at the same index is evidence of a revision,
    // not a definitive reroute. Hash in memory only; ignore display formatting.
    size_t key = 0;
    for (uint16_t id : {2, 3, 4, 5, 8, 9, 11, 13}) {
        if (const auto* p = findParam(f, id)) {
            const auto& b = p->payload;
            const auto h = b.empty() ? 0 : std::hash<std::string_view>{}(
                {reinterpret_cast<const char*>(b.data()), b.size()});
            key = (key * 131 + id) ^ h;
        }
    }
    ++turns_;
    auto old = seen_.find(idx);
    if (!seen_.empty() && (now - lastTurnMs_ >= 2000 ||
        (old != seen_.end() && (old->second != key ||
         (idx == 0 && count_ && seen_.size() == *count_ && seen_.size() > 1))))) {
        boundary(now, "new_burst");
    }
    if (seen_.empty()) ++burst_;
    lastTurnMs_ = now;
    pending_ = true;
    const auto prior = previous_.find(idx);
    const bool changed = prior != previous_.end() && prior->second != key;
    if (seen_.count(idx)) {
        ++repeats_;
    } else if (seen_.size() >= capacity) {
        if (++skipped_ == 1) emit(now, "turn_capacity_reached");
    } else {
        if (prior != previous_.end()) ++compared_;
        if (changed) ++changed_;
        seen_[idx] = key;
    }
    const auto* angle = findParam(f,11);
    std::ostringstream line;
    line << "rx=0x5202 burst=" << burst_ << " index=" << idx << " type=" << value(f,3)
         << " leg_m=" << value(f,5) << " text_bytes=" << bytesOf(f,2)
         << " road_bytes=" << bytesOf(f,4) << " exit_bytes=" << bytesOf(f,13)
         << " junction=" << value(f,9) << " angle="
         << (angle ? std::to_string(int16_t(paramU16(*angle))) : "-")
         << " changed=" << (prior == previous_.end() ? "-" : changed ? "1" : "0");
    emit(now, line.str());
}

void RouteGuidance::lane(const Fields& f, uint64_t now)
{
    ++lanes_;
    const auto groups = std::count_if(f.begin(), f.end(), [](const Param& p) { return p.id == 2; });
    emit(now, "rx=0x5204 index=" + value(f,1) + " groups=" + std::to_string(groups) +
              " description_bytes=" + bytesOf(f,3));
}

void RouteGuidance::receive(uint16_t id, const std::vector<uint8_t>& body, uint64_t now)
{
    // Production links subscribe normally but have no diagnostic sink.
    // Discard navigation frames before parsing or formatting their contents.
    if (!subscribed_ || !sink_) return;
    const bool known = id == state || id == maneuver || id == lanes;
    Fields f;
    const bool parsed = body.size() <= 65529 && parseParams(body.data(), body.size(), &f);
    // Resolve the source before printing any field in the frame. Most AMap
    // deltas and all maneuver/lane messages omit the source name.
    const auto* source = id == state ? findParam(f, 19) : nullptr;
    const bool fromAMap = source ? std::string_view(appName(source)) == "AMap" : amap_;
    if (fromAMap) trace(id, body, f, parsed, now);

    if (known && (!parsed || !valid(id, f))) {
        ++bad_;
        std::ostringstream line;
        line << "invalid msg=0x" << std::hex << id << std::dec << " bytes=" << body.size();
        if (parsed) {
            line << " id/len=";
            for (const auto& p : f) line << ' ' << p.id << '/' << p.payload.size();
        } else line << " malformed_tlv";
        emit(now, line.str());
        return;
    }
    // Invalid frames must not change the source of subsequent delta messages.
    if (source) amap_ = fromAMap;
    std::ostringstream ext;
    size_t extras = 0;
    if (parsed) for (const auto& p : f) {
        if (known && p.id <= lastKnown(id)) continue;
        ++extras;
        ext << ' ' << p.id << '/' << p.payload.size();
    }
    if (!known || extras) {
        ++extensions_;
        std::ostringstream line;
        line << "extension msg=0x" << std::hex << id << std::dec << " bytes=" << body.size()
             << " fields=" << extras << " id/len=" << (parsed ? ext.str() : "opaque");
        emit(now, line.str());
    }
    if (id == state) update(f, now);
    else if (id == maneuver) turn(f, now);
    else if (id == lanes) lane(f, now);
}

void RouteGuidance::tick(uint64_t now)
{
    if (!subscribed_ || !sink_) return;
    if (pending_ && now - lastTurnMs_ >= 2000) summary(now, "quiet");
    if (!quiet_ && !updates_ && !turns_ && !lanes_ && now - startMs_ >= 15000) {
        quiet_ = true;
        emit(now, "no_updates_after_15s");
    }
}

void RouteGuidance::finish(uint64_t now)
{
    if (!subscribed_) return;
    subscribed_ = false;
    if (!sink_) return;
    summary(now, "close");
    emit(now, "closed states=" + std::to_string(updates_) + " maneuvers=" + std::to_string(turns_) +
              " lanes=" + std::to_string(lanes_) + " invalid=" + std::to_string(bad_) +
              " extensions=" + std::to_string(extensions_));
}

} // namespace allplay
