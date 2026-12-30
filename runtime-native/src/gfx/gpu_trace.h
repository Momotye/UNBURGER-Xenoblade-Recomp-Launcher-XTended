// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] gpu_trace: a VK_AMD_buffer_marker before and after each traced GPU command, so a lost-device or freeze report
// names the commands around the one the GPU stopped in. Only used when NVIDIA checkpoints are unavailable.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "nxrt/gfx.h"

namespace nxrt::gfx::gputrace {

constexpr uint32_t kCheckpointBit = 0x80000000u;   // checkpoint marker values keep the low 31 bits for the tag ring

// After volkLoadDevice and before the record-thread command hooks. `marker` holds two words: reached, finished.
void install(const Buffer& marker, const std::vector<std::string>* tags);
void uninstall();
bool on();
uint32_t next();                   // command sequence number
uint32_t next_checkpoint();        // checkpoint marker value, distinct from command sequence numbers
uint32_t last();                   // last command sequence number
std::string report();              // commands around the two marker words, in recording order; empty when off

}  // namespace nxrt::gfx::gputrace
