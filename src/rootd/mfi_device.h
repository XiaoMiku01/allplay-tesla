#pragma once

#include "mfi/mfi_identity.h"

namespace allplay {

// The MP2 adapter needs separate register-select and read transactions.
class MfiBus {
public:
    virtual ~MfiBus() = default;
    virtual bool write(const uint8_t *bytes, size_t length) = 0;
    virtual bool read(uint8_t *bytes, size_t length) = 0;
};

std::unique_ptr<MfiBus> openVehicleMfiBus();

// Only a certificate and a successful local signature check qualify a source.
std::unique_ptr<core::mfi::IMfiIdentity> selectMfiIdentity(
    std::unique_ptr<MfiBus> bus, const std::string& fallbackDir, bool& hardware);

} // namespace allplay
