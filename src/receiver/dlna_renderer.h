#pragma once

#include "park_video.h"

#include <string>
#include <string_view>

namespace allplay {
struct DlnaReply {
    int status;
    std::string body;
    const char* reason = nullptr; // Fixed diagnostic label, never client data.
    unsigned upnpCode = 0;
    bool publicDidlResource = false;
};

// All calls, including tick(), run on the DLNA server thread. Only the
// dedicated ParkVideo route may start, display or control the media worker.
class DlnaRenderer {
public:
    explicit DlnaRenderer(ParkVideo& video, std::string phoneIP = {}, std::string localIP = {});
    static std::string_view service(std::string_view path);
    std::string description(std::string_view path, std::string_view uuid,
                            std::string_view name = "AllPlay") const;
    DlnaReply soap(std::string_view path, std::string_view soapAction, std::string_view body);
    std::string event(std::string_view path);
    void tick();

private:
    struct Item {
        std::string uri, metadata;
        std::shared_ptr<ParkResources> resources;
    };
    ParkVideo& video_;
    const std::string phoneIP_, localIP_;
    Item current_, next_;
    ParkState state_;
    unsigned volume_ = 100;
    bool muted_ = false;

    void stop();
    void clear();
    bool play();
    bool advance();
    std::string transport() const;
    std::string actions() const;
};
} // namespace allplay
