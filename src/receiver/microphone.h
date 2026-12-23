#pragma once

#include "port/media.h"
#include <memory>

// One capture device per phone request. Construction does not open the mic.
std::unique_ptr<core::IAudioInput> makeMicrophone();
