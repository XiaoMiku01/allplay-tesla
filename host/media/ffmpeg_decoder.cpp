#include "media/ffmpeg_decoder.h"

#include "common/log.h"
#include "media/ffmpeg_compat.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/mem.h>
}

#include <cstring>

namespace allplay {

namespace {

constexpr const char* kTag = "decode";

/// Append one AnnexB NALU to out (4-byte start code + data)
void appendNalu(std::vector<uint8_t>* out, const uint8_t* d, size_t n)
{
    static const uint8_t kStart[] = {0x00, 0x00, 0x00, 0x01};
    out->insert(out->end(), kStart, kStart + 4);
    out->insert(out->end(), d, d + n);
}

/// avcC record body -> AnnexB extradata (each SPS/PPS gets a start code).
/// Layout: [0]=1, [1..3]=profile/compat/level, [4]=length-prefix size-1, [5]=low 5 bits = SPS count,
///       then x N { u16BE len + SPS }, then 1 byte PPS count, then x M { u16BE len + PPS }.
/// Modeled on the H.264 branch of Android's MediaCodecSink.buildCsd().
bool avcCToAnnexB(const std::vector<uint8_t>& c, std::vector<uint8_t>* out)
{
    if (c.size() < 7) return false;
    size_t off = 5;
    const int numSps = c[off++] & 0x1f;
    for (int i = 0; i < numSps; ++i) {
        if (off + 2 > c.size()) return false;
        const size_t len = (size_t(c[off]) << 8) | size_t(c[off + 1]);
        off += 2;
        if (off + len > c.size()) return false;
        appendNalu(out, c.data() + off, len);
        off += len;
    }
    if (off >= c.size()) return false;
    const int numPps = c[off++];
    for (int i = 0; i < numPps; ++i) {
        if (off + 2 > c.size()) return false;
        const size_t len = (size_t(c[off]) << 8) | size_t(c[off + 1]);
        off += 2;
        if (off + len > c.size()) return false;
        appendNalu(out, c.data() + off, len);
        off += len;
    }
    return !out->empty();
}

/// hvcC record body -> AnnexB extradata (VPS/SPS/PPS taken array by array, each with a start code).
/// Layout: ... [21] low 2 bits = length-prefix size-1, [22] = array count,
///       then x N { 1B: type (low 6 bits) + u16BE count + x M { u16BE len + NAL } }.
bool hvcCToAnnexB(const std::vector<uint8_t>& c, std::vector<uint8_t>* out)
{
    if (c.size() < 23) return false;
    size_t off = 22;
    const int numArrays = c[off++];
    for (int a = 0; a < numArrays; ++a) {
        if (off + 3 > c.size()) return false;
        off += 1;   // array header (complete/type); type does not matter: take VPS/SPS/PPS all the same
        const int numNalus = (int(c[off]) << 8) | int(c[off + 1]);
        off += 2;
        for (int i = 0; i < numNalus; ++i) {
            if (off + 2 > c.size()) return false;
            const size_t len = (size_t(c[off]) << 8) | size_t(c[off + 1]);
            off += 2;
            if (off + len > c.size()) return false;
            appendNalu(out, c.data() + off, len);
            off += len;
        }
    }
    return !out->empty();
}

bool supportsVaapi(const AVCodec* decoder)
{
    if (!decoder) return false;
    for (int i = 0; const auto* config = avcodec_get_hw_config(decoder, i); ++i) {
        if (config->device_type == AV_HWDEVICE_TYPE_VAAPI &&
            config->pix_fmt == AV_PIX_FMT_VAAPI &&
            (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) return true;
    }
    return false;
}

AVPixelFormat selectVaapi(AVCodecContext*, const AVPixelFormat* formats)
{
    for (; *formats != AV_PIX_FMT_NONE; ++formats)
        if (*formats == AV_PIX_FMT_VAAPI) return *formats;
    // Failed hardware setup must retry with a clean software context.
    return AV_PIX_FMT_NONE;
}

bool containsH264Idr(const uint8_t* data, size_t len)
{
    // Both three- and four-byte AnnexB start codes end in 00 00 01.
    for (size_t i = 3; i < len; ++i)
        if ((data[i] & 31) == 5 && data[i-1] == 1 && !data[i-2] && !data[i-3]) return true;
    return false;
}

}  // namespace

FfmpegVideoDecoder::~FfmpegVideoDecoder()
{
    close();
    av_buffer_unref(&device_);
}

void FfmpegVideoDecoder::setHardwareDevice(AVBufferRef* device, bool hevcMain)
{
    AVBufferRef* next = device ? av_buffer_ref(device) : nullptr;
    if (device && !next) LOG_WARN("%s: VAAPI reference failed, using software", kTag);
    close();
    av_buffer_unref(&device_);
    device_ = next;
    hevc_ = device_ && hevcMain && supportsVaapi(avcodec_find_decoder(AV_CODEC_ID_HEVC))
        ? HevcStatus::Available : HevcStatus::Unavailable;
}

void FfmpegVideoDecoder::disableHardware(core::VideoCodec failedCodec)
{
    // Drop only this decoder's reference. The parked player owns its own.
    close();
    av_buffer_unref(&device_);
    hevc_ = failedCodec == core::VideoCodec::HEVC ? HevcStatus::RetryH264 : HevcStatus::Unavailable;
    LOG_WARN("%s: VAAPI disabled, %s", kTag, failedCodec == core::VideoCodec::HEVC ?
             "waiting for H.264 configuration" : "switching to H.264 software");
}

bool FfmpegVideoDecoder::fallbackToSoftware()
{
    if (!device_) return usable();
    disableHardware(codec_);
    // Neither HEVC parameter sets nor an HEVC keyframe can start AVC decoding.
    return codec_ == core::VideoCodec::H264 && !codecData_.empty() &&
           configure(codec_, codecData_) == Action::Rebuilt;
}

void FfmpegVideoDecoder::close()
{
    hardwareActive_ = false;
    if (ctx_) avcodec_free_context(&ctx_);
    if (pkt_) av_packet_free(&pkt_);
    if (frame_) av_frame_free(&frame_);
    ctx_ = nullptr;
    pkt_ = nullptr;
    frame_ = nullptr;
}

FfmpegVideoDecoder::Action
FfmpegVideoDecoder::configure(core::VideoCodec codec, const std::vector<uint8_t>& codecData)
{
    // The phone resends the same avcC in response to forceKeyFrame -- do not rebuild when the config is unchanged (otherwise periodic black frames)
    if (ctx_ && codec == codec_ && codecData == codecData_) return Action::Unchanged;

    // A configuration change can switch codecs. Never deliver its access
    // units to the old context, even if parsing the new configuration fails.
    close();
    const bool hevc = codec == core::VideoCodec::HEVC;
    if (hevc && !canDecodeHevc()) return Action::Failed;
    std::vector<uint8_t> extradata;
    const bool parsed = hevc ? hvcCToAnnexB(codecData, &extradata)
                             : avcCToAnnexB(codecData, &extradata);
    const AVCodec* dec = avcodec_find_decoder(hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
    if (!parsed || !dec) {
        if (!parsed)
            LOG_ERROR("%s: invalid %s configuration (%zu bytes)", kTag,
                      hevc ? "hvcC" : "avcC", codecData.size());
        else
            LOG_ERROR("%s: no %s decoder available", kTag, hevc ? "HEVC" : "H.264");
        if (hevc) disableHardware(codec);
        return Action::Failed;
    }

    if (!open(dec, extradata)) {
        if (!device_) {
            close();
            return Action::Failed;
        }
        disableHardware(codec);
        if (hevc) return Action::Failed; // Wait for avcC before opening a software decoder.
        if (!open(dec, extradata)) {
            close();
            return Action::Failed;
        }
    }

    codec_ = codec;
    codecData_ = codecData;
    // A sender may switch to AVC itself before the next control round trip.
    if (!hevc && !device_) hevc_ = HevcStatus::Unavailable;
    width_ = height_ = 0; // Updated by the first picture.
    LOG_INFO("%s: decoder configured %s, extradata %zu bytes (parameter sets converted to AnnexB)",
             kTag, hevc ? "HEVC" : "H.264", extradata.size());
    return Action::Rebuilt;
}

bool FfmpegVideoDecoder::open(const AVCodec* dec, const std::vector<uint8_t>& extradata)
{
    ctx_ = avcodec_alloc_context3(dec);
    if (!ctx_) return false;

    // extradata uses AnnexB (with start codes) -- if the first byte is 0x01, the decoder thinks the data is
    // length-prefixed and then decodes all fed AnnexB wrong. Must give a zero-padded buffer with +padding size.
    ctx_->extradata = static_cast<uint8_t*>(
        av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!ctx_->extradata) return false;
    std::memcpy(ctx_->extradata, extradata.data(), extradata.size());
    ctx_->extradata_size = int(extradata.size());

    // Slice threading only: frame threading delays output by N frames overall (N ~= core count),
    // and touch feedback is very latency-sensitive, so it is not worth it. A single-slice stream naturally degrades to one thread.
    ctx_->thread_count = 0;
    ctx_->thread_type  = FF_THREAD_SLICE;
    ctx_->pkt_timebase = {1, 1000000};
    ctx_->flags |= AV_CODEC_FLAG_COPY_OPAQUE;

    if (device_) {
        if (!supportsVaapi(dec) || !(ctx_->hw_device_ctx = av_buffer_ref(device_))) {
            LOG_WARN("%s: VAAPI setup unavailable for %s", kTag, dec->name);
            return false;
        }
        ctx_->get_format = selectVaapi;
        ctx_->thread_count = 1;
        // Keep the latest picture and a viewer snapshot alive beyond the callback.
        ctx_->extra_hw_frames = 3;
    }
    const int ret = avcodec_open2(ctx_, dec, nullptr);
    if (ret < 0) {
        LOG_ERROR("%s: %s open failed for %s (%d)", kTag, device_ ? "VAAPI" : "software", dec->name, ret);
        return false;
    }

    pkt_   = av_packet_alloc();
    frame_ = av_frame_alloc();
    return pkt_ && frame_;
}

bool FfmpegVideoDecoder::receiveAll(const std::function<void(const AVFrame*)>& onFrame)
{
    while (true) {
        const int ret = avcodec_receive_frame(ctx_, frame_);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) return true;
        if (ret < 0) {
            LOG_WARN("%s: avcodec_receive_frame error (%d)", kTag, ret);
            return !ctx_->hw_device_ctx;
        }
        if (ctx_->hw_device_ctx) {
            if (frame_->format != AV_PIX_FMT_VAAPI || !frame_->hw_frames_ctx ||
                (frame_->flags & AV_FRAME_FLAG_CORRUPT) || frame_->decode_error_flags) {
                LOG_WARN("%s: invalid VAAPI frame (format=%d, errors=%d)",
                         kTag, frame_->format, frame_->decode_error_flags);
                av_frame_unref(frame_);
                return false;
            }
            if (!hardwareActive_) {
                LOG_INFO("%s: VAAPI %s active, first surface %dx%d", kTag,
                         codec_ == core::VideoCodec::HEVC ? "HEVC" : "H.264",
                         frame_->width, frame_->height);
                hardwareActive_ = true;
            }
        }
        if (frame_->width > 0 && frame_->height > 0) {
            width_  = frame_->width;
            height_ = frame_->height;
        }
        onFrame(frame_);
        av_frame_unref(frame_);
    }
}

int64_t FfmpegVideoDecoder::arrivalUs(const AVFrame* frame)
{
    int64_t value = 0;
    if (frame && frame->opaque_ref && frame->opaque_ref->size == sizeof(value))
        std::memcpy(&value, frame->opaque_ref->data, sizeof(value));
    return value;
}

bool FfmpegVideoDecoder::decode(const uint8_t* data, size_t len,
                                const std::function<void(const AVFrame*)>& onFrame,
                                int64_t ptsUs, int64_t arrivalUs)
{
    if (!ctx_ || !pkt_) return false;

    // Only AVC can retry the current IDR in software. HEVC recovery requires
    // a fresh configuration from the sender.
    const auto recover = [&] {
        return ctx_->hw_device_ctx && fallbackToSoftware() &&
               containsH264Idr(data, len) && decode(data, len, onFrame, ptsUs, arrivalUs);
    };

    // Drain the output accumulated in the previous round first, so the send below does not hit EAGAIN
    if (!receiveAll(onFrame)) return recover();

    av_packet_unref(pkt_);
    if (av_new_packet(pkt_, int(len)) < 0) return false;
    // Attach time to the packet so delayed output keeps its own frame's PTS.
    pkt_->pts = ptsUs < 0 ? AV_NOPTS_VALUE : ptsUs;
    // Keep receiver time out of PTS/DTS. A missing diagnostic must never
    // discard a picture, and av_packet_unref releases the previous reference.
    if (arrivalUs > 0) {
        pkt_->opaque_ref = av_buffer_alloc(sizeof(arrivalUs));
        if (pkt_->opaque_ref)
            std::memcpy(pkt_->opaque_ref->data, &arrivalUs, sizeof(arrivalUs));
    }
    std::memcpy(pkt_->data, data, len);

    const int ret = avcodec_send_packet(ctx_, pkt_);
    if (ret < 0) {
        // EAGAIN: still cannot push after draining a round, so the decoder is backed up -- drop this frame but treat it as non-fatal
        if (ret == AVERROR(EAGAIN)) {
            LOG_WARN("%s: decoder backlogged, dropping one frame (%zu bytes)", kTag, len);
            return true;
        }
        LOG_WARN("%s: avcodec_send_packet error (%d)", kTag, ret);
        return recover();
    }

    return receiveAll(onFrame) || recover();
}

void FfmpegVideoDecoder::reset()
{
    if (ctx_) avcodec_flush_buffers(ctx_);
}

}  // namespace allplay
