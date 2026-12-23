#pragma once

#include <stdbool.h>
#include <sys/types.h>

// Single writer in the control thread. Refresh every second, even when one
// endpoint is missing, and close after the last update. No vehicle data here.
// True only after both identities and the atomic publication succeeded.
bool rootd_input_peers_update(const char *dir, const char *qtcar_exe,
                              const char *receiver_exe, uid_t user,
                              pid_t qtcar, pid_t rx);
void rootd_input_peers_close(void);
