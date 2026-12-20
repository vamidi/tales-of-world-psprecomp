#pragma once

#include "psprecomp/guest_memory.hpp"

#include <cstdint>

namespace tow1 {

void window_start();
void window_present(const psprecomp::GuestMemory &memory, std::uint32_t address,
                    std::uint32_t stride, std::uint32_t format);

// Arms a one-shot dump of the next presented frame.  Used to capture the first
// frame after an asynchronous guest transition (for example OSK completion).
void window_arm_post_osk_capture(const char *path);

// Schedules a button mask relative to the current present count.
void window_schedule_present_input(std::uint32_t mask, std::uint32_t delay_frames,
                                   std::uint32_t hold_frames);

// Same scheduler, named for the post-OSK input feature that uses it.
void window_schedule_post_osk_input(std::uint32_t mask, std::uint32_t delay_frames,
                                    std::uint32_t hold_frames);
void window_mark_post_osk();
// True once the guest has passed the name-entry OSK, i.e. the present counter
// is a gameplay clock instead of the total present count since boot.
bool window_post_osk_armed();
std::uint32_t window_post_osk_present_count();
void window_shutdown();

// Live PSP button mask sampled from the host window, or 0 when the window is
// unavailable. Bit assignments match sceCtrl's SceCtrlData buttons.
std::uint32_t window_buttons();
void window_set_override_buttons(std::uint32_t mask);

} // namespace tow1
