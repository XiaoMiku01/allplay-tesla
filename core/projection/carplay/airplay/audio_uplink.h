#pragma once

#include "bplist/bplist.h"
#include "port/media.h"
#include "port/udp.h"

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace core::airplay {

// Owned by one MainAudio stream. The control thread stops the worker before
// closing the UDP socket. No audio buffers are handed to a second session.
class AudioUplink {
public:
    static std::unique_ptr<AudioUplink> prepare(MakeAudioInput make, const UdpPeer& peer,
        IUdpSocket& socket, const bplist::NodePtr& setup, const std::vector<uint8_t>& secret);
    ~AudioUplink();
    void start();
    void pause();

private:
    explicit AudioUplink(IUdpSocket& socket) : socket_(socket) {}
    void run();
    IUdpSocket& socket_;
    UdpPeer peer_;
    uint16_t port_ = 0;
    int rate_ = 0, samples_ = 0;
    bool opus_ = false;
    uint32_t timestamp_ = 0, packets_ = 0;
    MakeAudioInput make_ = nullptr;
    std::vector<uint8_t> key_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace core::airplay
