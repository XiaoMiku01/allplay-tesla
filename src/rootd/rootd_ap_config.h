#pragma once

// One temporary onboard AP. Keep the radio, DHCP and both filter policies in sync.
#ifdef ALLPLAY_ATOM
// MCU2 ConnMan ignores the vtap prefix. Never adopt an existing interface.
#define ROOTD_AP_NAME "vtapallplay0"
#else
#define ROOTD_AP_NAME "allplayap0"
#endif
#define ROOTD_AP_DNS1 "1.1.1.1"
#define ROOTD_AP_DNS2 "8.8.8.8"
