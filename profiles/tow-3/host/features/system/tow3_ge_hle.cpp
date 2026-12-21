#include "tow3_ge_hle.hpp"

#include "tow3_env.hpp"
#include "tow3_ge.hpp"
#include "tow3_isolated_aot.hpp"
#include "psprecomp/common.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>

namespace tow3::features::ge_hle {
namespace {

constexpr std::uint32_t kIsolatedReturnSentinel = 0xDEADBEEFu;

// Reports the shape of one guest GE display list (diagnostic only).
void dump_ge_list(psprecomp::Runtime &runtime, std::uint32_t address,
                  std::uint32_t stall, std::uint32_t callback, const char *kind) {
    if (address == 0u) return;
    std::array<std::uint32_t, 1024> words{};
    std::uint32_t count = 0u;
    std::uint32_t primitives = 0u;
    bool terminated = false;
    for (; count < words.size(); ++count) {
        const std::uint32_t at = address + count * 4u;
        if (!runtime.memory().contains(at, 4u)) break;
        words[count] = runtime.memory().load32(at);
        const std::uint32_t opcode = words[count] >> 24u;
        if (opcode == 0x04u) ++primitives;
        if (opcode == 0x0Bu || opcode == 0x0Cu || opcode == 0x0Fu) {
            ++count;
            terminated = true;
            break;
        }
    }
    std::cerr << "[tow3-gelist] " << kind << " list=" << psprecomp::hex32(address)
              << " stall=" << psprecomp::hex32(stall)
              << " cb=" << psprecomp::hex32(callback)
              << " words=" << count << " prims=" << primitives
              << " term=" << (terminated ? "yes" : "no") << "\n";
    if (!tow3::env_present("PSPRECOMP_TOW3_GE_DUMP")) return;
    const std::uint32_t shown = std::min(count, 64u);
    for (std::uint32_t index = 0u; index < shown; ++index) {
        const std::uint32_t word = words[index];
        const std::uint32_t opcode = word >> 24u;
        const std::uint32_t argument = word & 0x00FFFFFFu;
        std::cerr << "[tow3-gelist]   +" << index * 4u << " "
                  << psprecomp::hex32(word) << " op=" << opcode
                  << " arg=" << psprecomp::hex32(argument);
        if (opcode == 0x04u) {
            std::cerr << " prim_type=" << (argument & 7u)
                      << " prim_count=" << (argument >> 16u);
        }
        std::cerr << "\n";
    }
}

} // namespace

void GeHleFeature::register_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceGe_user", 0xE47E40E4u, // sceGeEdramGetAddr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0x04000000u);
        });
    runtime.register_hle("sceGe_user", 0x1F6752ADu, // sceGeEdramGetSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0x00200000u);
        });
    runtime.register_hle("sceGe_user", 0xAB49E76Au, // sceGeListEnQueue
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            dump_ge_list(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6], "enqueue");
            ctx.set_gpr(2, tow3::ge_enqueue(rt, ctx.gpr[4], ctx.gpr[5],
                                            ctx.gpr[6]));
        });
    runtime.register_hle("sceGe_user", 0x1C0D95A6u, // sceGeListEnQueueHead
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            dump_ge_list(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6], "enqueue-head");
            ctx.set_gpr(2, tow3::ge_enqueue_head(rt, ctx.gpr[4], ctx.gpr[5],
                                                 ctx.gpr[6]));
        });
    runtime.register_hle("sceGe_user", 0x03444EB4u, // sceGeListSync
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow3::ge_sync(rt, ctx.gpr[4]);
            fire_finish_callback(rt, ctx);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xB287BD61u, // sceGeDrawSync
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow3::ge_draw_sync(rt);
            fire_finish_callback(rt, ctx);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xE0D68148u, // sceGeListUpdateStallAddr
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow3::ge_update_stall(rt, ctx.gpr[4], ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xA4FC06A4u, // sceGeSetCallback
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t descriptor = ctx.gpr[4];
            if (descriptor != 0u && rt.memory().contains(descriptor, 8u)) {
                callback_.function = rt.memory().load32(descriptor);
                callback_.argument = rt.memory().load32(descriptor + 4u);
            }
            std::cerr << "[tow3-ge-cb] set func="
                      << psprecomp::hex32(callback_.function)
                      << " arg=" << psprecomp::hex32(callback_.argument) << "\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0x05DB22CEu, // sceGeUnsetCallback
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            callback_.function = 0u;
            callback_.argument = 0u;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xB448EC0Du, // sceGeBreak
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0x4C06E472u, // sceGeContinue
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
}

void GeHleFeature::fire_finish_callback(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx) {
    if (callback_.function == 0u || callback_.running) return;
    if (!runtime.memory().contains(callback_.function, 4u)) return;
    callback_.running = true;
    ++callback_.calls;
    psprecomp::AllegrexContext callback_ctx = ctx;
    callback_ctx.set_gpr(4, 0u);
    callback_ctx.set_gpr(5, callback_.argument);
    callback_ctx.set_gpr(29, ctx.gpr[29] - 0x400u);
    const bool ok = run_isolated_aot(runtime, callback_ctx, callback_.function,
                                     kIsolatedReturnSentinel, 20000, "ge-callback");
    if (callback_.calls <= 8u || !ok) {
        std::cerr << "[tow3-ge-cb] call=" << callback_.calls
                  << " ok=" << (ok ? 1 : 0)
                  << " func=" << psprecomp::hex32(callback_.function)
                  << " arg=" << psprecomp::hex32(callback_.argument)
                  << " pc=" << psprecomp::hex32(callback_ctx.pc) << "\n";
    }
    callback_.running = false;
}

} // namespace tow3::features::ge_hle
