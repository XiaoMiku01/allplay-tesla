/**
 * @file   event_channel.h
 * @brief  Event channel (M4: HID/touch feedback + commands)
 * @author blt
 */

// ============================================================================
// core/airplay/event_channel.h - Event channel (M4: HID/touch feedback + commands)
// ============================================================================
// The iPhone connects to the eventPort from the SETUP response. The channel is encrypted with ControlCipher:
//   key = HKDF-SHA512(sharedSecret, "Events-Salt", "Events-*", 32)
//   write direction = "Events-Write-Encryption-Key", read direction = "Events-Read-Encryption-Key"
// Touch: encode contacts as an HID report and send it as the bplist body of POST /command
//   {"type":"hidSendReport","uuid":"2a2a2a2a","hidReport":<12B report>}
// Per the AirPlay event channel (sendCommand/sendTouch + HID touchReport).
#pragma once

#include "airplay/control_cipher.h"
#include "airplay/rtsp.h"
#include "port/tcp.h"
#include "port/control.h"
#include "park_reply_status.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace core::bplist { class Value; }

namespace core::airplay {

/// One touch contact (coordinates normalized 0..1 relative to the main screen resolution).
struct TouchPoint {
    float x = 0;
    float y = 0;
    bool  down = false;
};

// Event-channel commands use the HID descriptors advertised in /info.
std::shared_ptr<core::bplist::Value> mediaKeyCommand(core::MediaKey key, bool down);
std::shared_ptr<core::bplist::Value> nightModeCommand(bool night);

class EventChannel {
public:
    /// listener must already be bound (port known). sharedSecret = the shared secret from pair-verify.
    EventChannel(std::unique_ptr<core::ITcpListener> listener,
                 const std::vector<uint8_t>& sharedSecret,
                 int width, int height);
    ~EventChannel();
    EventChannel(const EventChannel&) = delete;

    uint16_t port() const { return port_; }
    void stop();

    /// Recompute the read/write keys from a new pair-verify sharedSecret and kick the old connection.
    /// The channel object is reused across sessions (the listening port stays the same), but the keys are **per session** — otherwise
    /// the phone cannot decrypt packets the host sends, and iOS terminates the entire CarPlay session.
    void rekey(const std::vector<uint8_t>& sharedSecret);

    /// Send a touch (normalized coordinates -> scaled to pixels -> HID report -> encrypted POST /command).
    bool sendTouch(const std::vector<TouchPoint>& contacts);

    /// Send an arbitrary command (bplist dict).
    bool sendCommand(const std::shared_ptr<core::bplist::Value>& cmd, uint64_t generation = 0,
                     bool trackViewArea = false);
    bool sendVideoAllowed(bool allowed, uint64_t generation, bool videoActive = false);
    // Delivery status only: 1 confirmed, -1 failed, 0 pending or not current.
    int videoAllowedReply(uint64_t generation, bool allowed) const;
    bool sendVideoReply(const std::shared_ptr<core::bplist::Value>& envelope,
                        uint64_t generation, uint64_t streamId) {
        return generation && streamId > 2 && sendCommandImpl(envelope, false, generation, false, nullptr, streamId);
    }
    bool sendIapMessage(const std::vector<uint8_t>& data, uint64_t generation);
    int viewAreaReply(uint64_t generation) const;
    uint64_t controlsGeneration() const;
    // Callback runs under mu_ and must only enqueue, never write to this channel.
    using IapReceiver = std::function<void(const std::vector<uint8_t>&)>;
    void setIapReceiver(IapReceiver receiver);

private:
    void run();   // accept + read side (decrypt + parse + send 200 ACK)
    /// Separate write thread: encrypt + send. See the .cpp for "why callers must not write directly".
    void writeLoop();
    /// Enqueue plaintext to send. Non-blocking — touch is called from the UI thread and must never wait on a socket here.
    bool submit(std::vector<uint8_t> plain, bool droppable, uint64_t iapCseq = 0, int videoAllowed = -1); // caller holds mu_
    bool sendCommandImpl(const std::shared_ptr<core::bplist::Value>& cmd, bool droppable,
                         uint64_t generation = 0, bool trackViewArea = false,
                         const std::vector<uint8_t>* iap = nullptr, uint64_t streamId = 0, int videoAllowed = -1);

    struct OutMsg {
        uint64_t generation;
        std::vector<uint8_t> plain;
        uint64_t iapCseq = 0;
        uint64_t videoCseq = 0;
        int videoAllowed = -1;
        bool droppable = false;   ///< true = a "newer supersedes older" packet like touch, may be dropped when the queue is full
    };

    std::unique_ptr<core::ITcpListener> listener_;
    int  width_ = 1280, height_ = 720;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::thread writer_;

    mutable std::mutex mu_; // protects the active event connection and generation
    uint64_t generation_ = 0;
    IapReceiver iapReceiver_;
    // Only the latest permission notice is eligible for resynchronization.
    struct { uint64_t seq = 0; int allowed = -1, reply = 0; } videoNotice_;
    struct EventCounts {
        uint64_t bytes = 0, requests = 0, replies = 0;
        uint64_t missing = 0, invalid = 0, unrelated = 0;
    } received_;
    std::string receiveDelta(const EventCounts& before) const;
    struct PendingIap { uint64_t seq, started; };
    std::deque<PendingIap> pendingIap_;
    struct PendingVideo {
        uint64_t seq, started;
        int allowed;
        EventCounts before;
        ::allplay::UnsequencedReplies unsequenced;
    };
    ::allplay::UnsequencedReplies unsequenced_;
    uint64_t intervalStarted_ = 0;
    void logUnsequenced(const RtspRequest& response);
    void flushUnsequenced(const char* reset);
    std::deque<PendingVideo> pendingVideo_;
    void expireVideo(const char* reset = nullptr);
    void handleReply(const RtspRequest& response);
    void expireIap(const char* reset = nullptr);
    std::shared_ptr<core::ITcpStream> stream_;
    std::shared_ptr<ControlCipher> cipher_;
    uint64_t cseq_ = 0;
    // Protected by mu_. The current event connection owns the latest view-area request.
    struct {
        uint64_t cseq = 0;
        int reply = 0;
    } viewArea_;
    std::vector<uint8_t> writeKey_, readKey_;
    std::vector<uint8_t> plain_;             // decrypted plaintext buffer on the read side (partial frame remainder)

    std::mutex outMu_;                       // protects the send queue
    std::condition_variable outCv_;
    std::deque<OutMsg> out_;
    size_t outBytes_ = 0;
    std::atomic<int> writeFails_{0};
};

}  // namespace core::airplay
