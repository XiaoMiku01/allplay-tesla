#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace allplay {

// This is all the view needs to know. No call identity crosses the GUI link.
enum class PhoneState : uint8_t { None, Ringing, Active };

// One tracker per authenticated iAP2 session. Only parse status, direction
// and the opaque call UUID. Skip any unsolicited contact details in place.
class PhoneTracker {
    std::map<std::string, PhoneState> calls;

    PhoneState reset() {
        calls.clear();
        return PhoneState::None;
    }

public:
    PhoneState update(const std::vector<uint8_t> &body) {
        int status = -1, direction = -1;
        std::string uuid;
        for (std::size_t offset = 0; offset < body.size();) {
            const auto left = body.size() - offset;
            if (left < 4) return reset();
            const auto *p = body.data() + offset;
            const std::size_t length = (p[0] << 8) | p[1];
            if (length < 4 || length > left) return reset();
            const unsigned id = (p[2] << 8) | p[3];
            if (id == 2) {
                if (status != -1 || length != 5 || p[4] > 6) return reset();
                status = p[4];
            } else if (id == 3) {
                if (direction != -1 || length != 5 || p[4] > 2) return reset();
                direction = p[4];
            } else if (id == 4) {
                if (!uuid.empty() || length < 6 || length > 69 || p[length-1]) return reset();
                for (std::size_t i = 4; i < length-1; ++i)
                    if (p[i] < 0x21 || p[i] > 0x7e) return reset();
                uuid.assign(reinterpret_cast<const char *>(p + 4), length - 5);
            }
            offset += length;
        }
        // Multiple calls have no unambiguous target for the HID Hook/Drop
        // controls. Do not act while a second call is held or waiting.
        if (status < 0 || uuid.empty()) return reset();
        if (status == 0 || status == 6) {
            calls.erase(uuid);
        } else {
            if (calls.size() >= 8 && !calls.count(uuid)) return reset();
            auto &state = calls[uuid];
            if (status == 2 && direction == 1) state = PhoneState::Ringing;
            else if (status == 4) state = PhoneState::Active;
            else state = PhoneState::None;
        }
        return calls.size() == 1 ? calls.begin()->second : PhoneState::None;
    }
};

} // namespace allplay
