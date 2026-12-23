#pragma once

#include <stdbool.h>
#include <sys/types.h>

// Called before the control reader starts, by the reader, and after it joins.
// None of the radio or QtCar startup code owns a policy transition.
void rootd_restore_start(void);
void rootd_restore_tick(pid_t qtcar, pid_t receiver, long long now_ms, bool confirmed);
bool rootd_restore_linked(void);
bool rootd_restore_close(void);
