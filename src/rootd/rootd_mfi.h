#pragma once
#include <stdbool.h>
#include <sys/types.h>

#ifdef __cplusplus
namespace core::mfi { class IMfiIdentity; }
using RootdMfiIdentity = core::mfi::IMfiIdentity;
extern "C" {
#else
typedef struct RootdMfiIdentity RootdMfiIdentity;
#endif

// Main thread, one identity for the daemon lifetime. Select before publishing
// readiness and keep it alive until both the channel and Bluetooth have stopped.
void rootd_mfi_select(const char *directory);
bool rootd_mfi_missing(void);
bool rootd_mfi_start(gid_t group);
const RootdMfiIdentity *rootd_mfi_identity(void);
void rootd_mfi_stop(void);

#ifdef __cplusplus
}
#endif
