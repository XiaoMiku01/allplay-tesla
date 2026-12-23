#pragma once

#include <cstdint>
#include <string>

extern "C" {
#include <libavformat/avformat.h>
}

namespace allplay {

// One instance per playback thread. Always close through this object so the
// caller-owned primary AVIO and any demuxer-owned child streams are released.
class ParkHttp {
public:
    explicit ParkHttp(AVIOInterruptCB cancel) : cancel_(cancel) {}
    ParkHttp(const ParkHttp&) = delete;
    ParkHttp& operator=(const ParkHttp&) = delete;
    int open(AVFormatContext** context, const std::string& url);
    void close(AVFormatContext** context);

private:
    static int interrupted(void*);
    static int openChild(AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**);
    static int closeChild(AVFormatContext*, AVIOContext*);
    AVIOInterruptCB cancel_;
    AVIOContext* primary_ = nullptr;
    int64_t openDeadline_ = 0;
    unsigned streams_ = 0;
};

} // namespace allplay
