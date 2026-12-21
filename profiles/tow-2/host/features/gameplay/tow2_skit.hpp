#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow2_scheduler.hpp"

#include <cstdint>

// Skit pacing model and diagnostics for Tales of the World: Radiant
// Mythology 2.
//
// The opening skit runs on top of the field display frame. Each skit line
// owns a text object reached through the skit controller's +0x08 pointer.
// The standard message-close path only consults fieldUI+0x704 (which the skit
// leaves at zero), so the text position at +0x11C never becomes -1. Once the
// text object latches an advance request (+0x12D) and the text has been
// revealed, this feature retires the text so the controller can run the next
// command. Without that model the opening skit blocks the whole field tick.
//
// Guest memory interpreted
// ------------------------
//   0x08DA0340  skit controller:
//                 +0x08  current skit text object
//                 +0x0C..+0x14 controller state words (diagnostic only)
//   object+0x74  skit window pointer
//   object+0x11C text position (-1 = finished)
//   object+0x12C text reveal byte
//   object+0x12D advance-request latch
//   object+0x718 text-complete byte
//   0x09FA1100  player leader (+0x1151 mode byte, +0x1174 camera target)
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW2_SKIT_WAIT=1  keep the true wait (disable the advance model)
//   PSPRECOMP_TOW2_SKIT_DIAG=1  log controller/object state every 30 frames
namespace tow2::features::skit {

class SkitFeature {
public:
    SkitFeature(Scheduler &scheduler, const std::uint64_t &present_count);
    SkitFeature(const SkitFeature &) = delete;
    SkitFeature &operator=(const SkitFeature &) = delete;

    // Called once per displayed frame from sceDisplaySetFrameBuf, after the
    // sound-task retirement model and before the field models.
    void on_frame(psprecomp::Runtime &runtime);

private:
    // Advances a waiting skit text object when the guest latched an advance
    // request. Gated by PSPRECOMP_TOW2_SKIT_WAIT.
    void advance_skit(psprecomp::Runtime &runtime);

    // Periodic controller/object diagnostic gated by PSPRECOMP_TOW2_SKIT_DIAG.
    void log_skit_state(psprecomp::Runtime &runtime) const;

    Scheduler &scheduler_;
    const std::uint64_t &present_count_;
    std::uint32_t retired_ = 0u; // bounded first-retirement log counter
};

} // namespace tow2::features::skit
