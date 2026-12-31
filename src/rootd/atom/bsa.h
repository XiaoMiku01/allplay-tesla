#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef ATOM_PHONES_TEST
#define ATOM_BSA_SOCKET "bsa-server"
#else
#define ATOM_BSA_SOCKET "/var/run/bsa_server/bt-daemon-socket"
#endif
bool atom_bsa_compatible(void);
// Resolve vendor symbols in the short-lived preflight or worker only.
bool atom_bsa_load(void);
int atom_bsa_worker(int fd);
