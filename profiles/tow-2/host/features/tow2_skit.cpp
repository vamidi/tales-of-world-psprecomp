// Skit pacing model and diagnostics for ToW2. See tow2_skit.hpp for the guest
// memory map and environment switches.
#include "tow2_skit.hpp"

#include "tow2_env.hpp"

#include "psprecomp/common.hpp"

#include <iostream>

namespace tow2::features::skit {
namespace {

constexpr std::uint32_t kSkitController = 0x08DA0340u;
constexpr std::uint32_t kLeader = 0x09FA1100u;

} // namespace

SkitFeature::SkitFeature(Scheduler &scheduler, const std::uint64_t &present_count)
    : scheduler_(scheduler), present_count_(present_count) {}

void SkitFeature::on_frame(psprecomp::Runtime &runtime) {
    advance_skit(runtime);
    log_skit_state(runtime);
}

void SkitFeature::advance_skit(psprecomp::Runtime &runtime) {
    // Skit advance model: each skit line has a text object reached through the
    // skit controller's +0x08 pointer. The standard message close path only
    // consults fieldUI+0x704 (which the skit leaves at zero), so the text
    // position at +0x11C never becomes -1. Once the object latches an advance
    // request (+0x12D) and the text is revealed, retire the text so the
    // controller can run the next command. PSPRECOMP_TOW2_SKIT_WAIT=1 keeps
    // the true wait.
    if (tow2::env_present("PSPRECOMP_TOW2_SKIT_WAIT")) return;
    auto &memory = runtime.memory();
    if (!memory.contains(kSkitController + 8u, 4u)) return;
    const std::uint32_t object = memory.load32(kSkitController + 8u);
    if (object == 0u) return;

    const std::uint32_t skitWindow = object + 0x74u;
    const std::uint32_t textPosition = object + 0x11Cu;
    const std::uint32_t advance = object + 0x12Du;
    const std::uint32_t textComplete = object + 0x718u;
    if (!memory.contains(skitWindow, 4u) ||
        !memory.contains(textPosition, 4u)) {
        return;
    }
    const std::uint32_t skit = memory.load32(skitWindow);
    const std::uint32_t position = memory.load32(textPosition);
    const std::uint32_t advanceFlag = memory.load8(advance);
    if (skit == 0u || advanceFlag == 0u ||
        position == 0u || position == 0xFFFFFFFFu) {
        return;
    }
    memory.store32(textPosition, 0xFFFFFFFFu);
    memory.store8(advance, 0u);
    memory.store8(object + 0x12Cu, 0u);
    memory.store8(textComplete, 0u);
    if (retired_++ < 16u) {
        std::cerr << "[tow2-skit] advance object="
                  << psprecomp::hex32(object)
                  << " position=" << psprecomp::hex32(position)
                  << " frame=" << present_count_
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
}

void SkitFeature::log_skit_state(psprecomp::Runtime &runtime) const {
    // Skit state diagnostic: the opening skit blocks the whole field tick, so
    // print the controller/line state periodically to see which wait the
    // dialogue is parked on.
    //   PSPRECOMP_TOW2_SKIT_DIAG=1
    if (!tow2::env_present("PSPRECOMP_TOW2_SKIT_DIAG") ||
        present_count_ % 30u != 0u) {
        return;
    }
    const auto &memory = runtime.memory();
    const std::uint32_t object =
        memory.contains(kSkitController + 8u, 4u)
            ? memory.load32(kSkitController + 8u) : 0u;
    std::cerr << "[tow2-skitdiag] frame=" << present_count_
              << " t_us=" << scheduler_.now_us()
              << " ctrl+8=" << psprecomp::hex32(object)
              << " ctrl+0C="
              << psprecomp::hex32(memory.load32(kSkitController + 0x0Cu))
              << " ctrl+10="
              << psprecomp::hex32(memory.load32(kSkitController + 0x10u))
              << " ctrl+14="
              << psprecomp::hex32(memory.load32(kSkitController + 0x14u));
    if (object != 0u && memory.contains(object + 0x71Cu, 4u)) {
        std::cerr << " obj+74="
                  << psprecomp::hex32(memory.load32(object + 0x74u))
                  << " obj+11C="
                  << psprecomp::hex32(memory.load32(object + 0x11Cu))
                  << " obj+12C="
                  << static_cast<unsigned>(memory.load8(object + 0x12Cu))
                  << " obj+12D="
                  << static_cast<unsigned>(memory.load8(object + 0x12Du))
                  << " obj+718="
                  << static_cast<unsigned>(memory.load8(object + 0x718u));
    }
    std::cerr << " leader+1151="
              << static_cast<unsigned>(memory.load8(kLeader + 4433u))
              << " leader+1174="
              << psprecomp::hex32(memory.load32(kLeader + 4468u))
              << "\n";
}

} // namespace tow2::features::skit
