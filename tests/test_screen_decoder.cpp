// No GPU required. Simulate VA-API at the libavcodec boundary, then
// decode the fallback frame with the actual H.264 software decoder.
#include "media/ffmpeg_decoder.h"
extern "C" {
#include <libavutil/hwcontext.h>
}
#include <cassert>
#include <cstring>

namespace {
using Decoder = allplay::FfmpegVideoDecoder;
using Codec = core::VideoCodec;
using Action = Decoder::Action;
using Hevc = Decoder::HevcStatus;
using Bytes = std::vector<uint8_t>;

// Parameter sets and a single black 32x32 IDR, generated with FFmpeg's
// color source, libx264/libx265, ultrafast preset and no B-frames.
const Bytes avcc = {
    1,66,192,10,255,225,0,22,103,66,192,10,218,37,176,17,0,0,3,0,1,0,0,3,0,30,
    15,18,38,160,1,0,4,104,206,15,200
};
const Bytes avcIdr = {0,0,0,1,101,136,132,58,38,40,0,9,2,201,215,94};
const Bytes hvcc = {
    1,1,96,0,0,0,144,0,0,0,0,0,30,240,0,252,253,248,248,0,0,15,3,
    160,0,1,0,24,64,1,12,1,255,255,1,96,0,0,3,0,144,0,0,3,0,0,3,0,30,186,2,64,
    161,0,1,0,40,66,1,1,1,96,0,0,3,0,144,0,0,3,0,0,3,0,30,160,66,8,89,110,146,147,
    11,192,90,2,0,0,3,0,2,0,0,3,0,30,16,162,0,1,0,6,68,1,192,115,192,137
};
const Bytes hevcIdr = {0,0,0,1,40,1,172,102,10,191,255,81,159,128};

enum class Fault { None, NoCodec, NoVaapi, Open, Send, Receive, Corrupt };
Fault fault = Fault::None;
bool queued = false;
int hwOpens = 0, swOpens = 0;

void checkSoftware(Decoder& d) {
    assert(d.codec() == Codec::H264 && d.hevcStatus() == Hevc::Unavailable);
    int pictures = 0;
    assert(d.decode(avcIdr.data(), avcIdr.size(), [&](const AVFrame* f) {
        ++pictures;
        assert(f->width == 32 && f->height == 32 && f->format == AV_PIX_FMT_YUV420P);
        assert(f->pts == 78 && Decoder::arrivalUs(f) == 90);
    }, 78, 90));
    assert(pictures == 1);
}

void failHevc(AVBufferRef* device, Fault failure) {
    Decoder d;
    fault = failure;
    d.setHardwareDevice(device, true);
    assert(d.canDecodeHevc());
    const int start = swOpens;
    auto action = d.configure(Codec::HEVC, hvcc);
    if (fault == Fault::Open) {
        assert(action == Action::Failed);
    } else {
        assert(action == Action::Rebuilt && d.codec() == Codec::HEVC);
        assert(d.configure(Codec::HEVC, hvcc) == Action::Unchanged);
        int pictures = 0;
        const bool ok = d.decode(hevcIdr.data(), hevcIdr.size(), [&](const AVFrame* f) {
            ++pictures;
            assert(f->format == AV_PIX_FMT_VAAPI && f->hw_frames_ctx);
        });
        if (fault == Fault::None) {
            assert(ok && pictures == 1);
            assert(!d.fallbackToSoftware()); // failed readback after successful hardware decode
        } else {
            assert(!ok && !pictures);
        }
    }
    assert(d.hevcStatus() == Hevc::RetryH264 && !d.usable());
    assert(d.configure(Codec::HEVC, hvcc) == Action::Failed);
    assert(!d.decode(hevcIdr.data(), hevcIdr.size(), {}) && swOpens == start);
    d.reset();
    assert(d.configure(Codec::H264, {}) == Action::Failed);
    assert(d.hevcStatus() == Hevc::RetryH264);
    assert(d.configure(Codec::H264, avcc) == Action::Rebuilt && swOpens == start + 1);
    checkSoftware(d);
}
} // namespace

extern "C" {
const AVCodec* __real_avcodec_find_decoder(AVCodecID);
const AVCodec* __wrap_avcodec_find_decoder(AVCodecID id) {
    return id == AV_CODEC_ID_HEVC && fault == Fault::NoCodec ? nullptr : __real_avcodec_find_decoder(id);
}
const AVCodecHWConfig* __wrap_avcodec_get_hw_config(const AVCodec*, int i) {
    static const AVCodecHWConfig cfg{AV_PIX_FMT_VAAPI, AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX,
                                     AV_HWDEVICE_TYPE_VAAPI};
    return i || fault == Fault::NoVaapi ? nullptr : &cfg;
}
int __real_avcodec_open2(AVCodecContext*, const AVCodec*, AVDictionary**);
int __wrap_avcodec_open2(AVCodecContext* ctx, const AVCodec* codec, AVDictionary** opts) {
    if (!ctx->hw_device_ctx) {
        ++swOpens;
        assert(codec->id == AV_CODEC_ID_H264);
        return __real_avcodec_open2(ctx, codec, opts);
    }
    ++hwOpens;
    queued = false;
    const AVPixelFormat formats[] = {AV_PIX_FMT_YUV420P, AV_PIX_FMT_VAAPI, AV_PIX_FMT_NONE};
    assert(ctx->get_format(ctx, formats) == AV_PIX_FMT_VAAPI && ctx->thread_count == 1);
    assert(ctx->extradata_size > 4 && !std::memcmp(ctx->extradata, "\0\0\0\1", 4));
    assert(ctx->extradata[4] == (codec->id == AV_CODEC_ID_HEVC ? 64 : 103));
    return fault == Fault::Open ? AVERROR(EIO) : 0;
}
int __real_avcodec_send_packet(AVCodecContext*, const AVPacket*);
int __wrap_avcodec_send_packet(AVCodecContext* ctx, const AVPacket* pkt) {
    if (!ctx->hw_device_ctx) return __real_avcodec_send_packet(ctx, pkt);
    if (fault == Fault::Send) return AVERROR(EIO);
    queued = true;
    return 0;
}
int __real_avcodec_receive_frame(AVCodecContext*, AVFrame*);
int __wrap_avcodec_receive_frame(AVCodecContext* ctx, AVFrame* f) {
    if (!ctx->hw_device_ctx) return __real_avcodec_receive_frame(ctx, f);
    if (!queued) return AVERROR(EAGAIN);
    queued = false;
    if (fault == Fault::Receive) return AVERROR(EIO);
    f->hw_frames_ctx = av_buffer_alloc(1);
    f->width = f->height = 32;
    f->format = AV_PIX_FMT_VAAPI;
    if (fault == Fault::Corrupt) f->flags |= AV_FRAME_FLAG_CORRUPT;
    return 0;
}
}

int main() {
    auto* device = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VAAPI);
    assert(device);
    for (auto f : {Fault::NoVaapi, Fault::NoCodec, Fault::None}) {
        Decoder d;
        fault = f;
        d.setHardwareDevice(device, f != Fault::None);
        assert(!d.canDecodeHevc() && d.configure(Codec::HEVC, hvcc) == Action::Failed);
    }
    for (auto f : {Fault::Open, Fault::Send, Fault::Receive, Fault::Corrupt, Fault::None})
        failHevc(device, f);
    assert(hwOpens == 5 && swOpens == 5);
    {
        Decoder d;
        fault = Fault::Send;
        d.setHardwareDevice(device, false); // H.264-only hardware remains usable
        assert(d.configure(Codec::H264, avcc) == Action::Rebuilt);
        checkSoftware(d); // retry the very same AVC IDR
        assert(hwOpens == 6 && swOpens == 6);
    }
    {
        Decoder d;
        d.setHardwareDevice(nullptr, true);
        assert(!d.canDecodeHevc());
        assert(d.configure(Codec::H264, avcc) == Action::Rebuilt);
        checkSoftware(d);
        fault = Fault::Open;
        d.setHardwareDevice(device, true);
        assert(d.configure(Codec::H264, avcc) == Action::Rebuilt);
        checkSoftware(d);
        assert(hwOpens == 7 && swOpens == 8);
    }
    {
        Decoder d;
        fault = Fault::None;
        d.setHardwareDevice(device, true);
        assert(d.configure(Codec::H264, avcc) == Action::Rebuilt);
        assert(d.configure(Codec::HEVC, hvcc) == Action::Rebuilt);
        assert(d.configure(Codec::HEVC, {}) == Action::Failed);
        assert(!d.usable() && d.hevcStatus() == Hevc::RetryH264);
    }
    assert(av_buffer_get_ref_count(device) == 1);
    av_buffer_unref(&device);
}
