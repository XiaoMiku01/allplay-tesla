#pragma once

#include "mfi/mfi_identity.h"
#include <sys/types.h>

namespace allplay {

inline constexpr char kMfiChannelPath[] = "/run/allplay-rootd.mfi";
inline constexpr size_t kMfiMaxCertificate = 16384;

// Rootd main thread only, under the daemon lock. Both the identity and
// rootd_control must outlive the channel. Tests use their own private directory.
bool startMfiChannel(gid_t group, const core::mfi::IMfiIdentity& identity,
                     const char* path = kMfiChannelPath);
void stopMfiChannel();

// Native receiver only. Returns null if no trusted identity becomes available.
// A test socket in a private directory may belong to the test user.
std::unique_ptr<core::mfi::IMfiIdentity> connectMfiChannel(
    const char* path = kMfiChannelPath, uid_t owner = 0);

} // namespace allplay
