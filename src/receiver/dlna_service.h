#pragma once

#include <atomic>
#include <thread>

namespace core::airplay { class Receiver; }
namespace allplay {
class ParkPlayer;
class ParkVideo;

class DlnaService {
    std::atomic<bool> closing{false};
    std::thread worker;
    void run(const core::airplay::Receiver&, ParkPlayer&, ParkVideo&);
public:
    DlnaService(const core::airplay::Receiver&, ParkPlayer&, ParkVideo&);
    ~DlnaService();
};
} // namespace allplay
