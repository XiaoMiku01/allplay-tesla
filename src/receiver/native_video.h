#pragma once

#include "carplay_controls.h"
#include <memory>
#include <cstdint>
struct _XDisplay;
extern "C" {
#include <libavutil/frame.h>
}

// The display and decoder share a VA device. The presentation thread alone
// owns the X11 destination, which the viewer supplies on the event pipe.
class NativeVideo {
    struct State;
    std::unique_ptr<State> state;
public:
    struct Timings {
        int64_t vaSyncUs = 0, vaPutUs = 0, xSyncUs = 0, notifyUs = 0;
    };
    // Negotiated phone image size, independent of the current QtCar window.
    NativeVideo(int width, int height);
    ~NativeVideo();
    AVBufferRef* device() const;
    // VA-API decode capability for the 8-bit HEVC Main UI stream only.
    bool supportsHevc() const;
    _XDisplay* parkConnection();
    static unsigned xErrorCount();
    void detach();
    bool attach(unsigned long window, unsigned long pixmap);
    bool present(const AVFrame* frame, bool fresh, bool split,
                 int64_t arrivalUs = 0, Timings* timings = nullptr,
                 CarplayCodec codec = CARPLAY_CODEC_UNKNOWN);
    static std::shared_ptr<AVFrame> download(const AVFrame* frame);
};
