// Synchronous isolated AOT calls used by the tow-2 profile.
//
// Several game routines only need to be poked for diagnostics or to model a
// missing producer (title scene start, scenario restore, table copies). The
// HLE scheduler stays out of the way: this helper interprets only the target
// routine and returns when it reaches the caller-supplied sentinel address.
#include "tow2_isolated_aot.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <iostream>

#include "psprecomp/common.hpp"

namespace tow2 {

bool run_isolated_aot(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx,
                      std::uint32_t entry,
                      std::uint32_t return_sentinel,
                      int max_steps,
                      const char *tag) {
    ctx.pc = entry;
    ctx.set_gpr(31, return_sentinel);

    // Remember the last dozen dispatched PCs so a fault or an unregistered PC
    // shows the path that led there (the guest is not observable otherwise).
    std::array<std::uint32_t, 12> recent{};
    std::size_t recent_count = 0u;
    auto record = [&](std::uint32_t pc) {
        recent[recent_count % recent.size()] = pc;
        ++recent_count;
    };
    auto dump_recent = [&]() {
        const std::size_t shown =
            std::min<std::size_t>(recent_count, recent.size());
        std::cerr << "[tow2-iso] " << tag << " recent:";
        for (std::size_t i = 0; i < shown; ++i) {
            const std::size_t index =
                (recent_count - shown + i) % recent.size();
            std::cerr << " " << psprecomp::hex32(recent[index]);
        }
        std::cerr << "\n[tow2-iso] " << tag << " regs: a0="
                  << psprecomp::hex32(ctx.gpr[4]) << " a1="
                  << psprecomp::hex32(ctx.gpr[5]) << " a2="
                  << psprecomp::hex32(ctx.gpr[6]) << " a3="
                  << psprecomp::hex32(ctx.gpr[7]) << " sp="
                  << psprecomp::hex32(ctx.gpr[29]) << " ra="
                  << psprecomp::hex32(ctx.gpr[31]) << "\n";
    };

    for (int step = 0; step < max_steps; ++step) {
        if (ctx.pc == return_sentinel) return true;
        record(ctx.pc);
        bool stepped = false;
        try {
            stepped = runtime.invoke_isolated_aot(ctx.pc, ctx);
        } catch (const std::exception &error) {
            std::cerr << "[tow2-iso] " << tag << " fault at pc="
                      << psprecomp::hex32(ctx.pc)
                      << " step=" << step
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7])
                      << " sp=" << psprecomp::hex32(ctx.gpr[29])
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " : " << error.what() << "\n";
            dump_recent();
            throw;
        }
        if (!stepped) {
            std::cerr << "[tow2-iso] " << tag
                      << " unresolved pc=" << psprecomp::hex32(ctx.pc)
                      << " step=" << step
                      << " registered="
                      << (runtime.has_function(ctx.pc) ? 1 : 0) << "\n";
            dump_recent();
            return false;
        }
    }
    std::cerr << "[tow2-iso] " << tag << " step limit=" << max_steps
              << " at pc=" << psprecomp::hex32(ctx.pc) << "\n";
    dump_recent();
    return false;
}

} // namespace tow2
