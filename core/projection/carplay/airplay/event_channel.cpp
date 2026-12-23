#include "airplay/event_channel.h"

#include "airplay/rtsp.h"
#include "bplist/bplist.h"
#include "common/log.h"
#include "crypto/hkdf.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace core::airplay {

namespace {
constexpr int kTimeoutMs = 100;   // short read timeout so we do not hold the lock long and stall sendTouch

/// HID report: 2 contacts x 6 bytes (slot | down | x u16le | y u16le), per the AirPlay HID touchReport format.
std::vector<uint8_t> touchReport(const std::vector<TouchPoint>& contacts, int width, int height)
{
    std::vector<uint8_t> r(12, 0);
    for (int slot = 0; slot < 2; ++slot) {
        const size_t off = size_t(slot) * 6;
        r[off] = uint8_t(slot);
        if (size_t(slot) >= contacts.size()) continue;
        const auto& c = contacts[slot];
        const uint16_t x = uint16_t(c.x * float(width));
        const uint16_t y = uint16_t(c.y * float(height));
        r[off + 1] = c.down ? 0x01 : 0x00;
        r[off + 2] = uint8_t(x & 0xff);
        r[off + 3] = uint8_t((x >> 8) & 0xff);
        r[off + 4] = uint8_t(y & 0xff);
        r[off + 5] = uint8_t((y >> 8) & 0xff);
    }
    return r;
}

/// Extract complete RTSP requests from the plaintext buffer; complete ones go to out and are removed, an incomplete tail stays in buf (wait for more bytes).
/// RTSP message parsing: find the \r\n\r\n header terminator, then take the body per Content-Length.
void parseMessages(std::vector<uint8_t>& buf, std::vector<RtspRequest>* out)
{
    const std::vector<uint8_t> delim = {'\r', '\n', '\r', '\n'};
    while (!buf.empty()) {
        // A keep-alive CRLF is not an incoming request. A lone CR may be split.
        size_t off = 0;
        while (off + 1 < buf.size() && buf[off] == '\r' && buf[off+1] == '\n') off += 2;
        if (off) buf.erase(buf.begin(), buf.begin() + off);
        auto it = std::search(buf.begin(), buf.end(), delim.begin(), delim.end());
        if (it == buf.end()) break;
        const size_t headLen = size_t(it - buf.begin());
        const size_t bodyStart = headLen + delim.size();

        RtspRequest req;
        std::string head(reinterpret_cast<const char*>(buf.data()), headLen);
        size_t lineStart = 0;
        bool first = true;
        while (lineStart <= head.size()) {
            size_t lineEnd = head.find("\r\n", lineStart);
            const std::string l = head.substr(
                lineStart, lineEnd == std::string::npos ? std::string::npos : lineEnd - lineStart);
            if (first) {
                std::istringstream iss(l);
                iss >> req.method >> req.uri >> req.version;
                first = false;
            } else if (!l.empty()) {
                const auto colon = l.find(':');
                if (colon != std::string::npos) {
                    std::string v = l.substr(colon + 1);
                    const size_t s = v.find_first_not_of(" \t");
                    auto name = l.substr(0, colon);
                    name.erase(name.find_last_not_of(" \t") + 1);
                    req.headers.emplace_back(std::move(name),
                                             s == std::string::npos ? "" : v.substr(s));
                }
            }
            if (lineEnd == std::string::npos) break;
            lineStart = lineEnd + 2;
        }

        long len = 0;
        const std::string cl = req.header("Content-Length");
        if (!cl.empty()) len = std::strtol(cl.c_str(), nullptr, 10);
        if (len < 0) len = 0;
        const size_t total = bodyStart + size_t(len);
        if (total > buf.size()) break;   // incomplete body, wait for more bytes
        req.body.assign(buf.begin() + bodyStart, buf.begin() + total);
        out->push_back(std::move(req));
        buf.erase(buf.begin(), buf.begin() + total);
    }
}

// Never infer a response's owner from timing or arrival order.
enum class Sequence { Valid, Missing, Invalid };
Sequence replySequence(const RtspRequest& response, uint64_t& seq)
{
    const std::string* field = nullptr;
    for (const auto& [name, value] : response.headers) {
        if (name.size() != 4 || !std::equal(name.begin(), name.end(), "cseq",
                [](unsigned char c, char lower) { return std::tolower(c) == lower; })) continue;
        if (field) return Sequence::Invalid; // duplicate, even with identical values
        field = &value;
    }
    if (!field) return Sequence::Missing;
    const auto end = field->data() + field->size();
    auto parsed = std::from_chars(field->data(), end, seq);
    if (parsed.ec != std::errc{} || !seq) return Sequence::Invalid;
    while (parsed.ptr != end && (*parsed.ptr == ' ' || *parsed.ptr == '\t')) ++parsed.ptr;
    return parsed.ptr == end ? Sequence::Valid : Sequence::Invalid;
}

uint64_t eventMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void iapDrop(uint64_t seq, const char* reason)
{
    if (seq) std::fprintf(stderr, "[iAP2] event=drop cseq=%llu reason=%s\n",
                          (unsigned long long)seq, reason);
}

/// Build a minimal 200 response (echoing CSeq), per RTSP 200 response construction.
std::vector<uint8_t> ackFor(const RtspRequest& req)
{
    std::string head = "RTSP/1.0 200 OK\r\n";
    const std::string cseq = req.header("CSeq");
    if (!cseq.empty()) head += "CSeq: " + cseq + "\r\n";
    head += "Content-Length: 0\r\n\r\n";
    return std::vector<uint8_t>(head.begin(), head.end());
}

}  // namespace

EventChannel::EventChannel(std::unique_ptr<core::ITcpListener> listener,
                           const std::vector<uint8_t>& sharedSecret,
                           int width, int height)
    : listener_(std::move(listener)), width_(width), height_(height)
{
    port_ = listener_->port();
    writeKey_ = crypto::hkdfSha512(sharedSecret, "Events-Salt", "Events-Write-Encryption-Key", 32);
    readKey_  = crypto::hkdfSha512(sharedSecret, "Events-Salt", "Events-Read-Encryption-Key", 32);
    stop_.store(false);
    thread_ = std::thread([this] { run(); });
    writer_ = std::thread([this] { writeLoop(); });
    LOG_INFO("Event channel ready :%u", port_);
}

EventChannel::~EventChannel() { stop(); }

std::string EventChannel::receiveDelta(const EventCounts& before) const
{
    // Aggregate per outstanding command. No raw headers, payloads or per-touch logs.
    std::ostringstream out;
    out << " generation=" << generation_ << " rx_bytes=" << received_.bytes - before.bytes
        << " requests=" << received_.requests - before.requests
        << " responses=" << received_.replies - before.replies
        << " missing_cseq=" << received_.missing - before.missing
        << " invalid_cseq=" << received_.invalid - before.invalid
        << " unrelated=" << received_.unrelated - before.unrelated
        << " buffered=" << plain_.size();
    return out.str();
}

void EventChannel::logUnsequenced(const RtspRequest& response)
{
    const bool http = response.method.rfind("HTTP/", 0) == 0;
    const auto code = ::allplay::UnsequencedReplies::parseStatus(response.uri);
    if (!unsequenced_.used) intervalStarted_ = eventMs();
    // Count each response once for the channel. Permission windows can overlap.
    for (auto& notice : pendingVideo_) notice.unsequenced.record(code, http);
    if (unsequenced_.record(code, http) && unsequenced_.used <= 4) {
        std::fprintf(stderr, "[ParkVideo] event=no_cseq protocol=%s status=%s body_bytes=%zu "
                     "generation=%llu pending_video=%zu\n",
                     http ? "HTTP" : "RTSP", ::allplay::UnsequencedReplies::label(code).c_str(),
                     response.body.size(), (unsigned long long)generation_, pendingVideo_.size());
    }
}

void EventChannel::flushUnsequenced(const char* reset)
{
    if (!unsequenced_.used) return;
    const auto elapsed = eventMs() - intervalStarted_;
    if (!reset && elapsed < 5000) return;
    std::fprintf(stderr, "[ParkVideo] event=no_cseq_summary generation=%llu elapsed_ms=%llu "
                 "reason=%s%s\n", (unsigned long long)generation_, (unsigned long long)elapsed,
                 reset ? reset : "interval", unsequenced_.summary().c_str());
    unsequenced_ = {};
}

void EventChannel::expireVideo(const char* reset)
{
    if (!reset || !std::strcmp(reset, "disconnect") || !std::strcmp(reset, "rekey"))
        flushUnsequenced(reset);
    while (!pendingVideo_.empty()) {
        const auto& p = pendingVideo_.front();
        if (!reset && eventMs() - p.started < 5000) break;
        if (videoNotice_.seq == p.seq) videoNotice_.reply = -1;
        std::fprintf(stderr, "[ParkVideo] allowed=%d event=no_reply cseq=%llu reason=%s%s%s\n",
                     p.allowed, (unsigned long long)p.seq, reset ? reset : "timeout",
                     receiveDelta(p.before).c_str(), p.unsequenced.summary().c_str());
        pendingVideo_.pop_front();
    }
}

void EventChannel::expireIap(const char* reset)
{
    if (pendingIap_.empty()) return;
    const auto now = eventMs();
    while (!pendingIap_.empty()) {
        const auto& p = pendingIap_.front();
        if (!reset && now - p.started < 5000) break;
        std::fprintf(stderr, "[iAP2] event=no_reply cseq=%llu reason=%s elapsed_ms=%llu\n",
                     (unsigned long long)p.seq, reset ? reset : "timeout",
                     (unsigned long long)(now - p.started));
        pendingIap_.pop_front();
    }
}

void EventChannel::handleReply(const RtspRequest& response)
{
    // A response may arrive during a blocking read across the timeout boundary.
    expireVideo();
    expireIap();
    ++received_.replies;
    uint64_t seq = 0;
    const auto key = replySequence(response, seq);
    if (key == Sequence::Missing) {
        ++received_.missing;
        logUnsequenced(response);
        return;
    }
    if (key == Sequence::Invalid) { ++received_.invalid; return; }
    const auto& status = response.uri;
    if (status.size() != 3 || status[0] < '2' || status[0] > '5' ||
        status[1] < '0' || status[1] > '9' || status[2] < '0' || status[2] > '9') {
        ++received_.unrelated;
        return;
    }
    const int result = status[0] == '2' ? 1 : -1;
    if (viewArea_.cseq == seq && !viewArea_.reply) {
        viewArea_.reply = result;
        return;
    }
    const auto matches = [seq](const auto& p) { return p.seq == seq; };
    auto video = std::find_if(pendingVideo_.begin(), pendingVideo_.end(), matches);
    if (video != pendingVideo_.end()) {
        if (videoNotice_.seq == seq) videoNotice_.reply = result;
        std::fprintf(stderr, "[ParkVideo] allowed=%d event=reply cseq=%llu status=%s elapsed_ms=%llu%s\n",
                     video->allowed, (unsigned long long)seq, status.c_str(),
                     (unsigned long long)(eventMs() - video->started), video->unsequenced.summary().c_str());
        pendingVideo_.erase(video);
        return;
    }
    auto it = std::find_if(pendingIap_.begin(), pendingIap_.end(), matches);
    if (it == pendingIap_.end()) { ++received_.unrelated; return; }
    std::fprintf(stderr, "[iAP2] event=reply cseq=%llu status=%s elapsed_ms=%llu\n",
                 (unsigned long long)seq, status.c_str(), (unsigned long long)(eventMs()-it->started));
    pendingIap_.erase(it);
}

void EventChannel::rekey(const std::vector<uint8_t>& sharedSecret)
{
    std::lock_guard<std::mutex> lk(mu_);
    writeKey_ = crypto::hkdfSha512(sharedSecret, "Events-Salt", "Events-Write-Encryption-Key", 32);
    readKey_  = crypto::hkdfSha512(sharedSecret, "Events-Salt", "Events-Read-Encryption-Key", 32);
    expireIap("rekey");
    expireVideo("rekey");
    cipher_.reset();
    plain_.clear();
    viewArea_ = {};
    if (stream_) stream_->close();   // the previous session's connection is invalid; its read thread will exit the inner loop on its own
    stream_.reset();
    // packets queued from the previous session would only confuse the phone if sent with the new key; drop them
    {
        std::lock_guard<std::mutex> ok(outMu_);
        for (const auto& msg : out_) iapDrop(msg.iapCseq, "rekey");
        out_.clear();
        outBytes_ = 0;
    }
}

void EventChannel::stop()
{
    if (stop_.exchange(true)) return;
    if (listener_) listener_->stop();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stream_) stream_->close();
    }
    outCv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (writer_.joinable()) writer_.join();
}

bool EventChannel::submit(std::vector<uint8_t> plain, bool droppable, uint64_t iapCseq, int videoAllowed)
{
    constexpr size_t kMaxQueuedBytes = 128 * 1024;
    std::lock_guard<std::mutex> lk(outMu_);

    if (droppable) {
        // Touch is a "position snapshot", so a new one directly replaces old ones not yet sent — during fast swipes
        // there are dozens to hundreds of packets per second, and queuing them only accumulates latency while the cursor cannot keep up.
        for (auto it = out_.begin(); it != out_.end();) {
            if (it->droppable) {
                outBytes_ -= it->plain.size();
                it = out_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (outBytes_ + plain.size() > kMaxQueuedBytes) {
        // A queue full of ACKs means the peer is not reading at all and the connection is dead; drop the oldest to free space
        if (!out_.empty()) {
            iapDrop(out_.front().iapCseq, "queue_full");
            if (out_.front().videoCseq && videoNotice_.seq == out_.front().videoCseq)
                videoNotice_.reply = -1;
            if (out_.front().videoCseq)
                std::fprintf(stderr, "[ParkVideo] allowed=%d event=drop cseq=%llu reason=queue_full\n",
                             out_.front().videoAllowed, (unsigned long long)out_.front().videoCseq);
            outBytes_ -= out_.front().plain.size();
            out_.pop_front();
        }
    }
    outBytes_ += plain.size();
    out_.push_back(OutMsg{generation_, std::move(plain), iapCseq,
                          videoAllowed >= 0 ? cseq_ : 0, videoAllowed, droppable});
    outCv_.notify_one();
    return true;
}

void EventChannel::writeLoop()
{
    for (;;) {
        OutMsg msg;
        {
            std::unique_lock<std::mutex> lk(outMu_);
            outCv_.wait(lk, [&] { return stop_.load() || !out_.empty(); });
            if (out_.empty()) return;   // stopped and nothing left to send
            msg = std::move(out_.front());
            out_.pop_front();
            outBytes_ -= msg.plain.size();
        }

        // Copy the two connection shared_ptrs and release the lock: the send below may block for a long time if the phone is not reading,
        // and must never block while holding mu_ (the read thread needs it to send ACKs, and the UI thread is waiting for this call to return).
        std::shared_ptr<core::ITcpStream> stream;
        std::shared_ptr<ControlCipher> cipher;
        {
            std::lock_guard<std::mutex> lk(mu_);
            // A command may already have left the queue when the phone disconnects.
            if (msg.generation != generation_ || !stream_ || !cipher_) {
                iapDrop(msg.iapCseq, "event_changed");
                if (msg.videoCseq)
                    std::fprintf(stderr, "[ParkVideo] allowed=%d event=drop cseq=%llu reason=event_changed\n",
                                 msg.videoAllowed, (unsigned long long)msg.videoCseq);
                continue;
            }
            if (msg.videoCseq && msg.videoCseq != videoNotice_.seq) {
                std::fprintf(stderr, "[ParkVideo] allowed=%d event=drop cseq=%llu reason=superseded\n",
                             msg.videoAllowed, (unsigned long long)msg.videoCseq);
                continue;
            }
            stream = stream_;
            cipher = cipher_;
            if (msg.videoCseq) {
                if (pendingVideo_.size() >= 16) expireVideo("trace_limit");
                pendingVideo_.push_back({msg.videoCseq, eventMs(), msg.videoAllowed, received_, {}});
            }
            if (msg.iapCseq) {
                // Register before writeAll so a fast reply cannot race registration.
                if (pendingIap_.size() >= 64) expireIap("trace_limit");
                pendingIap_.push_back({msg.iapCseq, eventMs()});
            }
        }

        auto framed = cipher->encrypt(msg.plain.data(), msg.plain.size());
        const bool ok = stream->writeAll(framed.data(), framed.size());
        if (msg.videoCseq) {
            std::fprintf(stderr, "[ParkVideo] allowed=%d event=write cseq=%llu ok=%d\n",
                         msg.videoAllowed, (unsigned long long)msg.videoCseq, int(ok));
            if (!ok) {
                std::lock_guard<std::mutex> lk(mu_);
                if (msg.generation == generation_ && videoNotice_.seq == msg.videoCseq)
                    videoNotice_.reply = -1;
                auto it = std::find_if(pendingVideo_.begin(), pendingVideo_.end(),
                                       [&](const auto& p){ return p.seq == msg.videoCseq; });
                if (it != pendingVideo_.end()) pendingVideo_.erase(it);
            }
        }
        if (msg.iapCseq) {
            std::fprintf(stderr, "[iAP2] event=write cseq=%llu ok=%d wire_bytes=%zu mono_ms=%llu\n",
                         (unsigned long long)msg.iapCseq, int(ok), framed.size(), (unsigned long long)eventMs());
            if (!ok) {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = std::find_if(pendingIap_.begin(), pendingIap_.end(),
                                       [&](const auto& p){ return p.seq == msg.iapCseq; });
                if (it != pendingIap_.end()) pendingIap_.erase(it);
            }
        }
        if (!ok) {
            const int n = writeFails_.fetch_add(1) + 1;
            if (n <= 5 || n % 50 == 0)
                LOG_WARN("Event channel write failed (attempt %d, %zu bytes, %s)", n, framed.size(),
                         msg.droppable ? "touch" : "command/ACK");
        }
    }
}

void EventChannel::run()
{
    while (!stop_.load()) {
        auto s = listener_->accept(200);
        if (!s) continue;
        LOG_INFO("Event channel: phone connected");

        {
            std::lock_guard<std::mutex> lk(mu_);
            ++generation_;
            videoNotice_ = {};
            received_ = {};
            unsequenced_ = {};
            viewArea_ = {};
            stream_ = std::move(s);
            cipher_ = std::make_shared<ControlCipher>(readKey_.data(), writeKey_.data());
            plain_.clear();
        }

        uint8_t buf[2048];
        while (!stop_.load()) {
            std::shared_ptr<core::ITcpStream> local;
            {
                std::lock_guard<std::mutex> lk(mu_);
                expireIap();
                expireVideo();
                local = stream_;
            }
            if (!local) break;

            // read raw ciphertext (no lock, otherwise sendTouch/forceKeyFrame would be slowed by the 100ms read timeout)
            const int n = local->read(buf, sizeof buf, kTimeoutMs);
            if (n < 0) break;          // disconnected
            if (n == 0) continue;      // timeout

            // decrypt + parse + send ACK (cipher is stateful, so lock for the whole block; writes are small packets and will not block reads for long)
            std::lock_guard<std::mutex> lk(mu_);
            if (!stream_ || !cipher_) break;
            received_.bytes += size_t(n);
            cipher_->feed(buf, size_t(n));
            std::vector<uint8_t> pt;
            while (cipher_->next(&pt)) {
                if (!pt.empty()) plain_.insert(plain_.end(), pt.begin(), pt.end());
                pt.clear();
            }
            if (cipher_->failed()) break;

            std::vector<RtspRequest> msgs;
            parseMessages(plain_, &msgs);
            for (const auto& m : msgs) {
                // Responses must never generate another ACK. Ignore unrelated or superseded commands.
                if (m.method.rfind("RTSP/", 0) == 0 || m.method.rfind("HTTP/", 0) == 0) {
                    handleReply(m);
                    continue;
                }

                ++received_.requests;
                if (m.method == "POST" && (m.uri.find("/command") != std::string::npos)) {
                    auto root = bplist::parse(m.body.data(), m.body.size());
                    const std::string type = root ? bplist::strOf(bplist::dictGet(root, "type")) : "";
                    if (type == "iAPSendMessage" && iapReceiver_) {
                        const auto params = bplist::dictGet(root, "params");
                        iapReceiver_(bplist::dataOf(bplist::dictGet(params, "data")));
                    }
                    LOG_INFO("Event channel received command type=%s body=%zu",
                             type == "iAPSendMessage" ? "iAPSendMessage" :
                             type == "forceKeyFrame" ? "forceKeyFrame" : "other", m.body.size());
                } else {
                    LOG_INFO("Event channel received request body=%zu", m.body.size());
                }
                // Even ACKs are only enqueued: the read thread must never stall here because the peer is not reading,
                // otherwise the entire channel (including touch) stops.
                submit(ackFor(m), false);
            }
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            expireIap("disconnect");
            expireVideo("disconnect");
            stream_.reset();
            cipher_.reset();
            plain_.clear();
            viewArea_ = {};
        }
    }
}

void EventChannel::setIapReceiver(IapReceiver receiver)
{
    std::lock_guard<std::mutex> lk(mu_);
    iapReceiver_ = std::move(receiver);
}

uint64_t EventChannel::controlsGeneration() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return !stop_ && stream_ ? generation_ : 0;
}

int EventChannel::videoAllowedReply(uint64_t generation, bool allowed) const
{
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_ || !stream_ || !generation || generation != generation_ ||
        videoNotice_.allowed != int(allowed)) return 0;
    return videoNotice_.reply;
}

int EventChannel::viewAreaReply(uint64_t generation) const
{
    std::lock_guard<std::mutex> lk(mu_);
    return !stop_ && stream_ && generation && generation == generation_ ? viewArea_.reply : 0;
}

bplist::Ptr mediaKeyCommand(core::MediaKey key, bool down)
{
    using namespace bplist;
    // mediaDescriptor() declares one byte indexing the usage list. Index 0
    // releases the key. The separate iAP2 report format does not apply here.
    uint8_t index;
    switch (key) {
    case core::MediaKey::Play:          index = 1; break;
    case core::MediaKey::Pause:         index = 2; break;
    case core::MediaKey::PlayPause:     index = 3; break;
    case core::MediaKey::NextTrack:     index = 4; break;
    case core::MediaKey::PreviousTrack: index = 5; break;
    case core::MediaKey::PhoneAccept:
    case core::MediaKey::PhoneEnd:
        // Index into this display's Telephony HID usage array (Hook / Drop).
        index = down ? (key == core::MediaKey::PhoneAccept ? 1 : 3) : 0;
        return dict({{"type", str("hidSendReport")}, {"uuid", str("2a2a2a2d")},
                     {"hidReport", data({index})}});
    case core::MediaKey::Siri:
    case core::MediaKey::Voice:
        return dict({{"type", str("requestSiri")},
                     {"params", dict({{"siriAction", u(down ? 2 : 3)}})}});
    default: return {};
    }
    if (!down) index = 0;
    return dict({{"type", str("hidSendReport")}, {"uuid", str("2a2a2a2c")},
                 {"hidReport", data({index})}});
}

bplist::Ptr nightModeCommand(bool night)
{
    using namespace bplist;
    return dict({{"type", str("setNightMode")},
                 {"params", dict({{"nightMode", boolean(night)}})}});
}

bool EventChannel::sendCommand(const std::shared_ptr<core::bplist::Value>& cmd, uint64_t generation,
                               bool trackViewArea)
{
    return sendCommandImpl(cmd, false, generation, trackViewArea);
}

bool EventChannel::sendVideoAllowed(bool allowed, uint64_t generation, bool videoActive)
{
    if (!generation) return false;
    auto cmd = bplist::dict({{"type", bplist::str("setVideoPlaybackAllowed")},
        {"params", bplist::dict({{"videoPlaybackAllowed", bplist::boolean(allowed)},
                                {"playbackStatus", bplist::str(allowed && videoActive ? "video" : "idle")}})}});
    return sendCommandImpl(cmd, false, generation, false, nullptr, 0, int(allowed));
}

bool EventChannel::sendIapMessage(const std::vector<uint8_t>& data, uint64_t generation)
{
    const auto cmd = bplist::dict({
        {"type", bplist::str("iAPSendMessage")},
        {"params", bplist::dict({{"data", bplist::data(data)}})}
    });
    return sendCommandImpl(cmd, false, generation, false, &data);
}

bool EventChannel::sendTouch(const std::vector<TouchPoint>& contacts)
{
    const auto report = touchReport(contacts, width_, height_);
    const auto cmd = bplist::dict({
        {"type",      bplist::str("hidSendReport")},
        {"uuid",      bplist::str("2a2a2a2a")},
        {"hidReport", bplist::data(report)},
    });
    // Keep both edges of quick taps in the bounded, asynchronous queue.
    return sendCommandImpl(cmd, false);
}

bool EventChannel::sendCommandImpl(const std::shared_ptr<core::bplist::Value>& cmd, bool droppable,
                                   uint64_t generation, bool trackViewArea,
                                  const std::vector<uint8_t>* iap, uint64_t streamId, int videoAllowed)
{
    // Only "build plaintext + enqueue" here; the actual encryption and send happen in the write thread,
    // so the UI thread never blocks in send() (this was the root cause of "freezes while swiping").
    std::vector<uint8_t> wire;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!stream_ || !cipher_) return false;   // the phone has not connected to the event channel yet

        if (stop_ || (generation && generation != generation_)) return false;
        const std::vector<uint8_t> body = bplist::serialize(cmd);
        char head[256];
        std::snprintf(head, sizeof head,
                      "POST /command RTSP/1.0\r\n"
                      "Content-Type: application/x-apple-binary-plist\r\n"
                      "Content-Length: %zu\r\n"
                      "CSeq: %llu\r\n\r\n",
                      body.size(), (unsigned long long)++cseq_);
        if (streamId) {
            const auto used = std::strlen(head) - 2; // insert before the empty line
            std::snprintf(head + used, sizeof head - used, "X-Apple-StreamID: %llu\r\n\r\n",
                          (unsigned long long)streamId);
        }
        wire.assign(head, head + std::strlen(head));
        wire.insert(wire.end(), body.begin(), body.end());
        if (iap) {
            const auto& f = *iap;
            const bool id = f.size() >= 16 && f[9] == 0x40 && f[10] == 0x40 && f[13] == 0x1d && f[14] == 1;
            const char* kind = id ? "0x1d01" : f.size() == 6 ? "detect" : f.size() == 9 ? "ack" :
                               f.size() > 9 && (f[4] & 0x80) ? "syn" : "data";
            std::fprintf(stderr, "[iAP2] event=queued cseq=%llu kind=%s frame_bytes=%zu plist_bytes=%zu "
                         "offset_width=%u rtsp_bytes=%zu mono_ms=%llu\n", (unsigned long long)cseq_,
                         kind, f.size(), body.size(), body.size() >= 32 ? unsigned(body[body.size()-26]) : 0u,
                         wire.size(), (unsigned long long)eventMs());
        }
        if (!submit(std::move(wire), droppable, iap ? cseq_ : 0, videoAllowed)) return false;
        if (videoAllowed >= 0) videoNotice_ = {cseq_, videoAllowed, 0};
        if (videoAllowed >= 0)
            std::fprintf(stderr, "[ParkVideo] allowed=%d event=queued cseq=%llu\n",
                         videoAllowed, (unsigned long long)cseq_);
        if (trackViewArea) viewArea_ = {cseq_, 0};
        return true;
    }
}

}  // namespace core::airplay
