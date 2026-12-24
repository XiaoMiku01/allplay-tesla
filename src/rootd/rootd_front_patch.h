#pragma once

#include "rootd_adapter.h"
#include "rootd_front_image.h"

typedef struct {
    FrontImage expected;
    uint32_t product, soc;
    uint16_t rom, patch, lmp;
} FrontPatch;

// Read versions only. A mismatch does not imply the chip is unpatched.
FrontFirmware rootd_front_probe(DBusConnection *bus, const AllplayAdapter *a, FrontPatch *report);
bool rootd_front_tcu_ready(FrontImage *image);
