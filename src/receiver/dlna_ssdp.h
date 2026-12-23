#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace allplay {

// Single-threaded discovery for one paired phone on the active hotspot.
// The caller owns authentication, HTTP service and the lifetime of the link.
class DlnaSsdp {
public:
    DlnaSsdp();
    ~DlnaSsdp();
    DlnaSsdp(const DlnaSsdp&) = delete;
    DlnaSsdp& operator=(const DlnaSsdp&) = delete;

    bool start(const std::string& localIPv4, unsigned ifindex,
               const std::string& pairedPhoneIPv4, const std::string& uuid,
               uint16_t httpPort);
    void poll();
    void stop();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace allplay
