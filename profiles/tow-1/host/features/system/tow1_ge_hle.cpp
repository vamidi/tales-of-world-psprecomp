// GE + display HLE feature for ToW1.
//
// See tow1_ge_hle.hpp for the imported contract, guest addresses and env knobs.
#include "tow1_ge_hle.hpp"

#include "tow1_env.hpp"
#include "tow1_ge.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>

namespace tow1::features::ge_hle {
namespace {

bool ge_diag_enabled() {
    static const bool enabled = tow1::env_present("PSPRECOMP_GE_DIAG");
    return enabled;
}

} // namespace

void GeHleFeature::dump_ge_list(psprecomp::Runtime &rt,
                                std::uint32_t address, std::uint32_t stall,
                                std::uint32_t callback, const char *kind) {
    if (!ge_diag_enabled() || address == 0u || ge_diag_lists_ >= 40u) return;
    ++ge_diag_lists_;
    const std::string current_name = callbacks_.current_thread_name != nullptr
        ? callbacks_.current_thread_name() : std::string("?");
    const std::int32_t current_uid = callbacks_.current_uid != nullptr
        ? callbacks_.current_uid() : 0;
    std::array<std::uint32_t, 512> words{};
    std::uint32_t count = 0u;
    bool has_prim = false;
    bool all_zero = true;
    for (; count < words.size(); ++count) {
        const std::uint32_t at = address + count * 4u;
        if (!rt.memory().contains(at, 4u)) break;
        words[count] = rt.memory().load32(at);
        if (words[count] != 0u) all_zero = false;
        const std::uint32_t opcode = words[count] >> 24u;
        if (opcode == 0x04u) has_prim = true;
        if (opcode == 0x0Bu || opcode == 0x0Cu) {
            ++count;
            break;
        }
    }
    std::cerr << "[tow1-ge] " << kind << " list=" << psprecomp::hex32(address)
              << " stall=" << psprecomp::hex32(stall)
              << " cb=" << psprecomp::hex32(callback)
              << " words=" << count
              << " prim=" << (has_prim ? "yes" : "no")
              << " zero=" << (all_zero ? "yes" : "no")
              << " uid=" << current_uid
              << " name=\"" << current_name << "\"\n";
    if ((!has_prim && ge_diag_lists_ != 1u) || ge_diag_prim_lists_ >= 4u)
        return;
    if (has_prim) ++ge_diag_prim_lists_;
    for (std::uint32_t index = 0u; index < count; ++index) {
        const std::uint32_t word = words[index];
        const std::uint32_t opcode = word >> 24u;
        const std::uint32_t argument = word & 0x00FFFFFFu;
        std::cerr << "[tow1-ge]   +" << std::setw(4) << index * 4u
                  << " " << psprecomp::hex32(word)
                  << " op=" << std::setw(2) << opcode
                  << " arg=" << psprecomp::hex32(argument) << "\n";
    }
}

void GeHleFeature::display_wait_tick() {
    if (tow1::env_present("PSPRECOMP_TOW1_NO_WAIT_TIME")) return;
    if (callbacks_.set_now_us != nullptr && callbacks_.now_us != nullptr)
        callbacks_.set_now_us(callbacks_.now_us() + 16683u);
    ++vblank_wait_generation_;
}

void GeHleFeature::register_hle(psprecomp::Runtime &runtime,
                                const Callbacks &callbacks) {
    callbacks_ = callbacks;

    // -----------------------------------------------------------------------
    // sceGe_user display-list contract: enqueue/sync forward to tow1_ge.cpp.
    // -----------------------------------------------------------------------
    runtime.register_hle("sceGe_user", 0xE47E40E4u, // sceGeEdramGetAddr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0x04000000u);
        });
    runtime.register_hle("sceGe_user", 0x1F6752ADu, // sceGeEdramGetSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0x00200000u);
        });
    runtime.register_hle("sceGe_user", 0xAB49E76Au, // sceGeListEnQueue
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            dump_ge_list(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6], "enqueue");
            ctx.set_gpr(2, ge_enqueue(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6]));
        });
    runtime.register_hle("sceGe_user", 0x1C0D95A6u, // sceGeListEnQueueHead
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            dump_ge_list(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6], "enqueue-head");
            ctx.set_gpr(2, ge_enqueue_head(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6]));
        });
    runtime.register_hle("sceGe_user", 0x03444EB4u, // sceGeListSync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            ge_sync(rt, ctx.gpr[4]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xB287BD61u, // sceGeDrawSync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            ge_draw_sync(rt);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xE0D68148u, // sceGeListUpdateStallAddr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (tow1::env_present("PSPRECOMP_TOW1_GE_STALL_DIAG")) {
                static std::uint32_t logged = 0u;
                if (logged++ < 24u) {
                    std::cerr << "[tow1-ge-stall] id=" << ctx.gpr[4]
                              << " stall=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
                }
            }
            ge_update_stall(ctx.gpr[4], ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xA4FC06A4u, // sceGeSetCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0x05DB22CEu, // sceGeUnsetCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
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

    // -----------------------------------------------------------------------
    // sceDisplay contract: framebuffer presents, vblank clock and queries.
    // -----------------------------------------------------------------------
    runtime.register_hle("sceDisplay", 0x0E20F177u, // sceDisplaySetMode
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            display_mode_ = ctx.gpr[4];
            display_width_ = ctx.gpr[5];
            display_height_ = ctx.gpr[6];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x289D82FEu, // sceDisplaySetFrameBuf
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            framebuffer_ = ctx.gpr[4];
            framebuffer_stride_ = ctx.gpr[5];
            framebuffer_format_ = ctx.gpr[6];
            if (ge_diag_enabled()) {
                std::cerr << "[tow1-ge] framebuf="
                          << psprecomp::hex32(framebuffer_)
                          << " stride=" << framebuffer_stride_
                          << " format=" << framebuffer_format_
                          << " sync=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
            }
            ge_set_framebuffer(rt, framebuffer_, framebuffer_stride_,
                               framebuffer_format_);
#if defined(__SWITCH__)
            // Opt-in: drive the cooperative guest clock from wall time on each
            // present. The title task busy-polls the module queue, so without
            // new virtual time the delayed cSoundManager never wakes and the
            // title never submits GE lists.
            if (tow1::env_present("PSPRECOMP_TOW1_WALL_CLOCK")) {
                static const auto wall_start = std::chrono::steady_clock::now();
                const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - wall_start).count();
                const std::uint64_t now = callbacks_.now_us != nullptr
                    ? callbacks_.now_us() : 0u;
                if (elapsed > 0 && static_cast<std::uint64_t>(elapsed) > now &&
                    callbacks_.set_now_us != nullptr) {
                    callbacks_.set_now_us(static_cast<std::uint64_t>(elapsed));
                }
                // Safe cooperative yield at present (outside the module queue):
                // lets a delayed worker whose wall-clock deadline has passed run.
                if (callbacks_.delay_current_thread != nullptr)
                    callbacks_.delay_current_thread(rt, ctx, 0u);
                return;
            }
#endif
            if (tow1::env_present("PSPRECOMP_TOW1_VBLANK_DIAG")) {
                static std::uint64_t frames = 0u;
                static std::uint64_t last_avc = 0u;
                const std::uint64_t now = callbacks_.now_us != nullptr
                    ? callbacks_.now_us() : 0u;
                const std::uint64_t avc = callbacks_.movie_avc_decode_calls != nullptr
                    ? callbacks_.movie_avc_decode_calls() : 0u;
                if (frames < 80u || (frames % 1000u) == 0u)
                    std::cerr << "[tow1-vblank] frame=" << frames
                              << " now_us=" << now
                              << " vcount=" << (now / 16683u)
                              << " avc_delta=" << (avc - last_avc) << "\n";
                last_avc = avc;
                ++frames;
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x36CDFADEu, // sceDisplayWaitVblankStart
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            display_wait_tick();
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x46F186C3u, // sceDisplayWaitVblankStartCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            display_wait_tick();
            const bool movie_eof = callbacks_.movie_video_eof != nullptr &&
                                   callbacks_.movie_video_eof();
            if (movie_eof &&
                rt.memory().contains(0x08DB61D0u, 4u) &&
                rt.memory().load32(0x08DB61D0u) == 0u &&
                callbacks_.wake_thread_by_name != nullptr &&
                callbacks_.wake_thread_by_name("ModuleDispatcher")) {
                if (callbacks_.delay_current_thread != nullptr)
                    callbacks_.delay_current_thread(rt, ctx, 0u);
                return;
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x8EB9EC49u, // sceDisplayWaitVblankCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            display_wait_tick();
            if (tow1::env_present("PSPRECOMP_TOW1_WAIT_DIAG")) {
                static std::uint32_t logged = 0u;
                if (logged < 12u) {
                    ++logged;
                    const std::uint64_t now = callbacks_.now_us != nullptr
                        ? callbacks_.now_us() : 0u;
                    std::cerr << "[tow1-wait] pc=" << psprecomp::hex32(ctx.pc)
                              << " ra=" << psprecomp::hex32(ctx.gpr[31])
                              << " flag=" << psprecomp::hex32(
                                     rt.memory().load32(0x08DB61D0u))
                              << " state=" << psprecomp::hex32(
                                     rt.memory().load32(0x08E0E3C8u))
                              << " next=" << psprecomp::hex32(
                                     rt.memory().load32(0x08E0E3CCu))
                              << " now=" << now << "\n";
                }
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x984C27E7u, // sceDisplayWaitVblank
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            display_wait_tick();
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x9C6EAAD7u, // sceDisplayGetVcount
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const char *tick_text = tow1::env_value("PSPRECOMP_TOW1_VCOUNT_TICK");
            if (tick_text == nullptr || *tick_text == '\0')
                tick_text = "1000";
            static const std::uint64_t interval =
                std::max<std::uint64_t>(1u, std::strtoull(tick_text, nullptr, 0));
            static std::uint64_t calls = 0u;
            if (++calls >= interval) {
                calls = 0u;
                if (vblank_wait_generation_ != vblank_tick_generation_) {
                    // A real vblank wait already produced this frame's time.
                    vblank_tick_generation_ = vblank_wait_generation_;
                } else {
                    if (callbacks_.now_us != nullptr &&
                        callbacks_.set_now_us != nullptr) {
                        callbacks_.set_now_us(callbacks_.now_us() + 16683u);
                    }
                    if (callbacks_.reschedule_next_vblank != nullptr)
                        callbacks_.reschedule_next_vblank();
                    if (callbacks_.signal_sleep_semaphore_for_vblank != nullptr)
                        callbacks_.signal_sleep_semaphore_for_vblank();
                }
            }
            if (tow1::env_present("PSPRECOMP_TOW1_WAIT_DIAG")) {
                static std::uint32_t logged = 0u;
                if (logged < 16u) {
                    ++logged;
                    const std::uint64_t now = callbacks_.now_us != nullptr
                        ? callbacks_.now_us() : 0u;
                    std::cerr << "[tow1-vcount] ra=" << psprecomp::hex32(ctx.gpr[31])
                              << " pc=" << psprecomp::hex32(ctx.pc)
                              << " now=" << now << "\n";
                }
            }
            const std::uint64_t now = callbacks_.now_us != nullptr
                ? callbacks_.now_us() : 0u;
            ctx.set_gpr(2, static_cast<std::uint32_t>(now / 16683u));
        });
    runtime.register_hle("sceDisplay", 0xDBA6C4C4u, // sceDisplayGetFramePerSec
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.fpr[0] = 59.94f;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0xEEDA2E54u, // sceDisplayGetFrameBuf
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 4u))
                rt.memory().store32(ctx.gpr[4], framebuffer_);
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], framebuffer_stride_);
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(ctx.gpr[6], framebuffer_format_);
            ctx.set_gpr(2, 0u);
        });
}

} // namespace tow1::features::ge_hle
