#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"

#include <cstdint>

// System-service HLE feature for Tales of the World: Radiant Mythology 3.
//
// Owns the non-kernel SDK contracts the guest calls during boot:
//   * SysMemUserForUser version/printf shims;
//   * UtilsForUser cache-maintenance no-ops, GPIO and libc clock/time;
//   * scePower battery/clock queries (healthy AC-powered PSP);
//   * StdioForUser standard descriptors;
//   * sceSuspendForUser power locks and the volatile memory window;
//   * sceOpenPSID;
//   * LoadExecForUser exit callback registration and exit.
//
// Partition allocation and ThreadMan live in KernelCore; sceUtility lives in
// UtilityFeature.
namespace tow3::features::system {

class SystemServicesFeature {
public:
    explicit SystemServicesFeature(Scheduler &scheduler);
    SystemServicesFeature(const SystemServicesFeature &) = delete;
    SystemServicesFeature &operator=(const SystemServicesFeature &) = delete;

    // Installs all system-service NID handlers. Must be called once before run.
    void register_hle(psprecomp::Runtime &runtime);

private:
    void register_sysmem_misc(psprecomp::Runtime &runtime);
    void register_utils(psprecomp::Runtime &runtime);
    void register_power(psprecomp::Runtime &runtime);
    void register_stdio(psprecomp::Runtime &runtime);
    void register_suspend(psprecomp::Runtime &runtime);
    void register_open_psid(psprecomp::Runtime &runtime);
    void register_load_exec(psprecomp::Runtime &runtime);

    void print_guest_printf(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx);
    void get_time_of_day(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx);
    void lock_volatile_memory(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx);
    void unlock_volatile_memory(psprecomp::Runtime &runtime,
                                psprecomp::AllegrexContext &ctx);

    Scheduler &scheduler_;
    bool volatile_memory_locked_ = false;
};

} // namespace tow3::features::system
