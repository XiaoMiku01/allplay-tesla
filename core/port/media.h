/**
 * @file   media.h
 * @brief  Video output abstraction (decoding + display in one)
 * @author blt
 */

// ============================================================================
// core/port/media.h — video output abstraction (decoding + display in one)
// ============================================================================
// core feeds "decoded AnnexB frames" into this interface; how decoding/rendering happens is up to the platform:
//   Android = MediaCodec → SurfaceView (hardware decode, csd uses avcC/hvcC)
//   desktop = ffmpeg decode → SDL texture
//
// ⚠️ Threading: configure()/feedAnnexB() come from the ScreenStream thread, while reset() comes from the RTSP thread
//    (/command forceKeyFrame). Implementations must handle locking.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace core {

enum class VideoCodec { H264, HEVC };

class IVideoOutput {
public:
    virtual ~IVideoOutput() = default;

    // Queried by the control thread while frames arrive on the video thread.
    // RetryH264 means the sender must supply a new AVC configuration.
    enum class HevcStatus { Unavailable, Available, RetryH264 };
    virtual HevcStatus hevcStatus() const { return HevcStatus::Unavailable; }

    /// Called after receiving the config frame (avcC/hvcC); codecData = ISO BMFF avcC/hvcC record (without the fourcc).
    virtual void configure(VideoCodec codec, int width, int height,
                           const std::vector<uint8_t>& codecData) = 0;

    /// Feed one AnnexB frame (NALU prefixed with 00 00 00 01, possibly containing multiple NALUs).
    /// Returning false means it could not be queued (decoder busy/no input buffer, frame dropped);
    /// the caller should re-gate and wait for the next keyframe, to avoid accumulating corruption after a broken P-frame reference chain.
    virtual bool feedAnnexB(const uint8_t* data, size_t len) = 0;

    /// Sender presentation time in microseconds, negative if absent. The epoch
    /// is unrelated to the receiver's clock. arrivalUs is local monotonic
    /// time at the end of the body read, zero if not available.
    virtual bool feedAnnexBTimed(const uint8_t* data, size_t len, int64_t /*ptsUs*/,
                                 int64_t /*arrivalUs*/) {
        return feedAnnexB(data, len);
    }

    /// Keyframe recovery: reset decoder / reference chain (called by core after a lost keyframe).
    virtual void reset() = 0;

    /// Flush the decoder before a new IDR (clear the reference chain, avoid a garbled first frame on scene changes).
    virtual void flush() = 0;

    /// Screen stream metadata, including area-only changes without new codec data.
    /// Values are unvalidated floats from the sender, in coded-frame pixels.
    virtual void viewArea(float /*codedWidth*/, float /*codedHeight*/, float /*x*/, float /*y*/,
                          float /*width*/, float /*height*/) {}
};

// ---------------------------------------------------------------------------
// Audio output (CarPlay audio streams 100/101/102, RTP over UDP)
// ---------------------------------------------------------------------------
enum class AudioCodec { AAC_LC, OPUS, LPCM };

// A single requested microphone turn. Open and read on its worker only.
class IAudioInput {
public:
    virtual ~IAudioInput() = default;
    virtual bool open(int rate) = 0;
    virtual bool read(int16_t* samples, size_t count, const std::atomic<bool>& stop) = 0;
};
using MakeAudioInput = std::unique_ptr<IAudioInput>(*)();

class IAudioOutput {
public:
    virtual ~IAudioOutput() = default;

    // Route by the negotiated stream, independently of its codec.
    enum class Role { Main, Alternate };
    virtual std::unique_ptr<IAudioOutput> makeStream(Role) { return {}; }

    /// Called once after the audio format is negotiated (on every audio stream SETUP/rebuild).
    virtual void configure(AudioCodec codec, int sampleRate, int channels) = 0;

    /// Feed one decrypted RTP payload (one frame of audio data). sample = RTP timestamp (for reordering/clocking).
    virtual void feed(const uint8_t* payload, size_t len, uint32_t sample) = 0;

    /// Reset when the stream ends/is rebuilt.
    virtual void reset() = 0;
};

}  // namespace core
