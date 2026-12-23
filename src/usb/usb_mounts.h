#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Visit each writable USB filesystem once per scan. Both dirfd and mountpoint
// are borrowed until visit returns. Only use dirfd for filesystem operations.
void usb_mounts(void (*visit)(int dirfd, const char *mountpoint,
                              unsigned long long mount_id, void *opaque),
                void *opaque);

#ifdef __cplusplus
}
#endif
