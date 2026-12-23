#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

extern "C" {
#include <libavformat/avformat.h>
}

namespace allplay {
struct ParkResources;
class AppOrigins;

// One instance per playback thread. Always close through this object so the
// caller-owned primary AVIO and any demuxer-owned child streams are released.
class ParkHttp {
public:
    explicit ParkHttp(AVIOInterruptCB cancel, std::shared_ptr<ParkResources> resources = {})
        : cancel_(cancel), resources_(std::move(resources)) {}
    ParkHttp(const ParkHttp&) = delete;
    ParkHttp& operator=(const ParkHttp&) = delete;
    int open(AVFormatContext** context, const std::string& url);
    void close(AVFormatContext** context);

private:
    static int interrupted(void*);
    static int openChild(AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**);
    static int closeChild(AVFormatContext*, AVIOContext*);
    AVIOInterruptCB cancel_;
    std::shared_ptr<ParkResources> resources_;
    std::shared_ptr<AppOrigins> origins_;
    AVIOContext* primary_ = nullptr;
    int64_t openDeadline_ = 0;
    unsigned streams_ = 0;
};

} // namespace allplay
