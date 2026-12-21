#pragma once

#include <cstdint>

// Game-specific guest addresses for Tales of the World: Radiant Mythology 3
// (NPJH50353, SHA-256 59ada394...).
//
// Only addresses that have been observed in the tow-3 executable belong here.
// Features take the values they need through this struct so a new discovery is
// one edit in one place instead of a literal inside a feature implementation.
// A value of 0 means "not discovered yet" and disables the model that needs it.
namespace tow3 {

struct GameAddresses {
    // sceKernelSleepThreadCB caller that yields for one vblank (module pump).
    std::uint32_t pump_sleep_cb_return_address = 0u;

    // Global pointer to the sound manager whose embedded music task is retired
    // when the host audio backend is silent.
    std::uint32_t sound_manager_global = 0u;

    // Movie loop diagnostics: return-address window and polled state globals.
    std::uint32_t movie_loop_ra_begin = 0u;
    std::uint32_t movie_loop_ra_end = 0u;
    std::uint32_t movie_task_state_global_a = 0u;
    std::uint32_t movie_task_state_global_b = 0u;
};

inline constexpr GameAddresses kGameAddresses{};

} // namespace tow3
