#pragma once

#include "psprecomp/guest_memory.hpp"

#include <cstdint>

namespace tow3 {

void window_start();
void window_present(const psprecomp::GuestMemory &memory, std::uint32_t address,
                    std::uint32_t stride, std::uint32_t format);
void window_shutdown();

// Live PSP button mask sampled from the host presenter, or 0 when the display
// is unavailable. Bit assignments match sceCtrl's SceCtrlData buttons.
std::uint32_t window_buttons();

// Host-side input overrides ORed into every pad read (diagnostics/scripts).
// Returns the previous mask.
std::uint32_t window_set_override_buttons(std::uint32_t mask);

// Number of frames presented so far.  Guest threads do not advance while the
// host is waiting, so this is also the frame clock for diagnostics.
std::uint32_t window_present_count();

} // namespace tow3
