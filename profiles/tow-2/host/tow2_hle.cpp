#include "tow2_hle.h"
#include "tow2_env.hpp"
#include "features/tow2_pad_input.hpp"
#include "features/tow2_intro_movie.hpp"
#include "features/tow2_title_screen.hpp"
#include "features/tow2_character_creation.hpp"
#include "features/tow2_field.hpp"
#include "features/tow2_audio.hpp"
#include "features/tow2_io.hpp"
#include "features/tow2_diagnostics.hpp"
#include "features/tow2_skit.hpp"
#include "tow2_isolated_aot.hpp"
#include "kernel/tow2_kernel_objects.hpp"
#include "kernel/tow2_memory_partitions.hpp"
#include "kernel/tow2_scheduler.hpp"
#include "kernel/tow2_kernel.hpp"

#include "tow2_ge.hpp"
#include "tow2_hostfont.hpp"
#include "tow2_libfont.hpp"
#include "tow2_mpeg.hpp"
#include "tow2_window.hpp"

#include "generated_units.hpp"

#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// ============================================================================
// ToW2 HLE core
// ============================================================================
//
// This translation unit owns the remaining host-side PSP OS emulation for the
// Tales of the World: Radiant Mythology 2 profile and wires the kernel
// subsystem classes together:
//
//   * kernel classes (host/kernel/): MemoryPartitions (guest allocation arena),
//     Scheduler (threads, priorities, delays, ready queue, thread end waits)
//     and KernelObjects (semaphores, mutexes, event flags, mailboxes,
//     callbacks, SleepSema/vblank model);
//   * IoFileMgr (guest files under the game root, raw UMD sector reads, EZBIND
//     archive indexing), ModuleMgr (main EBOOT + libfile.prx), sceLibFont
//     (guest font contract backed by the host rasterizer),
//   * the PS2/PSP audio HLE (sceAudio ports, sceSasCore VAG/ADSR mixer,
//     sceAtrac3plus streaming) on top of the host audio backend,
//   * display/boot HLE (framebuffer selection, vblank waits, input, GE list
//     enqueue/sync stubs forwarded to tow2_ge.cpp),
//   * the remaining game-specific diagnostics and reverse-engineering models
//     that have not been moved into a feature module yet (skit pacing, other
//     tracing hooks).
//
// Dedicated feature modules live under host/features/ (each exposes a class
// with private state; the core owns one instance of each):
//   tow2_title_screen.{hpp,cpp}   title-screen state, reserved thread entries,
//                                 archive/mount probes, GE draw stub.
//   tow2_intro_movie.{hpp,cpp}    opening-movie PSMF decode, sceMpeg HLE,
//                                 ringbuffer/AU model, movie diagnostics.
//   tow2_pad_input.{hpp,cpp}      deterministic pad/analog scripts and the
//                                 periodic "press Start to begin" helper.
//   tow2_character_creation.{hpp,cpp} charmake archive flag, wait pump model,
//                                 character allocation capture and traces.
//   tow2_field.{hpp,cpp}          field/scene models (scenario restore, actor
//                                 append, field control).
//   tow2_diagnostics.{hpp,cpp}    tracing hooks and reverse-engineering probes.
//   tow2_skit.{hpp,cpp}           skit advance pacing model and diagnostics.
//   tow2_audio.{hpp,cpp}          sceAudio/sceSasCore/sceAtrac3plus HLE.
//   tow2_io.{hpp,cpp}             IoFileMgr/ModuleMgr/EZBIND/UMD HLE.
//   kernel/tow2_kernel.{hpp,cpp}  KernelCore owning partitions/scheduler/objects
//                                 and SysMem/ThreadMan HLE registration.
//   tow2_libfont.{hpp,cpp}        sceLibFont guest HLE over the host rasterizer.
// Shared helpers: tow2_env.hpp (getenv_s wrapper), tow2_isolated_aot.*
// (synchronous isolated guest calls used by probes/models). Kernel subsystem
// classes live under host/kernel/.
//
// Naming and diagnostics conventions:
//   * g_* variables are mutable host state; k* are compile-time constants.
//   * Every guest address is written in hex with the 0x08.../0x09... PSP user
//     RAM layout; a comment beside an address says what the game stores there.
//   * HLE handlers receive the guest arguments in ctx.gpr[4..] and write the
//     return value to ctx.gpr[2] (v0), matching the MIPS o32 ABI.
//   * Diagnostic environment variables are read through tow2::env_present /
//     tow2::env_value; they only gate stderr logging or optional models and
//     never change behavior unless the name says so.
//
// Entry points called from tow2_bootstrap.cpp:
//   register_hle()        installs all NID handlers and feature HLE.
//   register_overrides()  replaces selected generated guest functions after
//                         the generated registry has been installed.
//   report_threads()      prints the shutdown scheduler/kernel state.

namespace psprecomp {
// Defined by the renamed libfile.prx corpus.
void libfile_register_generated_functions(Runtime &runtime);
}

namespace tow2 {
namespace {

// Top-of-user-RAM and module-start stack constants live in
// kernel/tow2_scheduler.cpp. Title-screen thread entry addresses and state
// live in features/tow2_title_screen.cpp.

// Boot-level display state. The real GE interpreter/presenter arrives in a
// later phase; these values let the guest configure a framebuffer now.
std::uint32_t g_display_mode = 0u;
std::uint32_t g_display_width = 480u;
std::uint32_t g_display_height = 272u;
std::uint32_t g_framebuffer = 0u;
std::uint32_t g_framebuffer_stride = 0u;
std::uint32_t g_framebuffer_format = 0u;
bool g_volatile_memory_locked = false;
std::int32_t g_savedata_status = 0;
std::int32_t g_osk_status = 0;
std::uint32_t g_osk_params = 0u;

std::uint64_t g_present_count = 0u;

// Kernel subsystems: partition arena, thread scheduler and kernel objects.
// The scheduler uses the partition bump pointer as its stack floor; kernel
// objects block and wake threads through the scheduler.
KernelCore g_kernel_core;

// Host services owned by this HLE core. They have no static mutable globals of
// their own; all feature state lives inside these instances and is configured
// in register_hle()/register_overrides() before the runtime starts.
features::pad_input::PadInputFeature g_pad_input;
features::intro_movie::IntroMovieFeature g_intro_movie;
features::title_screen::TitleScreenFeature g_title_screen(g_kernel_core.scheduler(), g_kernel_core.partitions());
features::character_creation::CharacterCreationFeature g_character_creation(g_kernel_core.scheduler());
features::io::IoFeature g_io(g_kernel_core.scheduler(), g_intro_movie, g_character_creation,
                             g_title_screen);
features::field::FieldFeature g_field(g_kernel_core.scheduler(), g_present_count,
                                      g_character_creation);
features::diagnostics::DiagnosticsFeature g_diagnostics(
    g_kernel_core.scheduler(), g_kernel_core.objects(), g_pad_input, g_title_screen, g_intro_movie,
    g_present_count);
features::skit::SkitFeature g_skit(g_kernel_core.scheduler(), g_present_count);
features::audio::AudioFeature g_audio(g_kernel_core.scheduler(), g_present_count);
LibFontFeature g_libfont(g_kernel_core.scheduler());

constexpr std::uint32_t kIsolatedReturnSentinel = 0xDEADBEEFu;
// GE finish callback registered through sceGeSetCallback. The guest render
// loop arms one and then sleeps waiting for the signal, so a sync must invoke
// it or the first title frame is also the last.
std::uint32_t g_ge_callback_func = 0u;
std::uint32_t g_ge_callback_arg = 0u;
bool g_ge_callback_running = false;
std::uint64_t g_ge_callback_calls = 0u;

void fire_ge_callback(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx) {
    if (g_ge_callback_func == 0u || g_ge_callback_running) return;
    if (!runtime.memory().contains(g_ge_callback_func, 4u)) return;
    g_ge_callback_running = true;
    ++g_ge_callback_calls;
    psprecomp::AllegrexContext callback_ctx = ctx;
    callback_ctx.set_gpr(4, 0u);
    callback_ctx.set_gpr(5, g_ge_callback_arg);
    callback_ctx.set_gpr(29, ctx.gpr[29] - 0x400u);
    const bool ok = run_isolated_aot(runtime, callback_ctx, g_ge_callback_func,
                                     kIsolatedReturnSentinel, 20000,
                                     "ge-callback");
    if (g_ge_callback_calls <= 8u || !ok) {
        std::cerr << "[tow2-ge-cb] call=" << g_ge_callback_calls
                  << " ok=" << (ok ? 1 : 0)
                  << " func=" << psprecomp::hex32(g_ge_callback_func)
                  << " arg=" << psprecomp::hex32(g_ge_callback_arg)
                  << " pc=" << psprecomp::hex32(callback_ctx.pc) << "\n";
    }
    if (tow2::env_present("PSPRECOMP_TOW2_GE_CB_DIAG") &&
        g_kernel_core.scheduler().now_us() >= 10000000u) {
        std::uint32_t flag = 0u;
        if (runtime.memory().contains(0x09FA3DF0u, 4u))
            flag = runtime.memory().load32(0x09FA3DF0u);
        std::cerr << "[tow2-ge-cb] t_us=" << g_kernel_core.scheduler().now_us()
                  << " call=" << g_ge_callback_calls
                  << " ok=" << (ok ? 1 : 0)
                  << " func=" << psprecomp::hex32(g_ge_callback_func)
                  << " arg=" << psprecomp::hex32(g_ge_callback_arg)
                  << " flag=" << psprecomp::hex32(flag) << "\n";
    }
    g_ge_callback_running = false;
}

// Walks the GE display list a guest enqueues and reports what it contains.
// Nothing is rasterized: this only measures whether the title screen actually
// submits work, and which command subset a renderer would have to implement.
void dump_tow2_ge_list(psprecomp::Runtime &rt, std::uint32_t address,
                       std::uint32_t stall, std::uint32_t callback,
                       const char *kind) {
    static std::uint32_t dumped = 0u;
    static std::uint32_t prim_lists = 0u;
    static std::uint64_t total_lists = 0u;
    static std::uint64_t total_words = 0u;
    static std::uint64_t total_prims = 0u;
    ++total_lists;
    if (address == 0u) return;
    if (!tow2::env_present("PSPRECOMP_TOW2_GE_DUMP") && total_lists != 1u) {
        return;
    }

    std::array<std::uint32_t, 1024> words{};
    std::uint32_t count = 0u;
    std::uint32_t prims = 0u;
    bool terminated = false;
    for (; count < words.size(); ++count) {
        const std::uint32_t at = address + count * 4u;
        if (!rt.memory().contains(at, 4u)) break;
        words[count] = rt.memory().load32(at);
        const std::uint32_t opcode = words[count] >> 24u;
        if (opcode == 0x04u) ++prims;
        if (opcode == 0x0Bu || opcode == 0x0Cu || opcode == 0x0Fu) {
            ++count;
            terminated = true;
            break;
        }
    }
    total_words += count;
    total_prims += prims;

    if (!tow2::env_present("PSPRECOMP_TOW2_GE_DUMP")) {
        std::cerr << "[tow2-gelist] first " << kind
                  << " list=" << psprecomp::hex32(address)
                  << " words=" << count << " prims=" << prims
                  << " term=" << (terminated ? "yes" : "no") << "\n";
        return;
    }
    if (dumped >= 24u) {
        if (total_lists % 5000u == 0u) {
            std::cerr << "[tow2-gelist] totals lists=" << total_lists
                      << " words=" << total_words
                      << " prims=" << total_prims << "\n";
        }
        return;
    }
    ++dumped;

    std::array<std::uint32_t, 256> histogram{};
    for (std::uint32_t index = 0u; index < count; ++index) {
        ++histogram[words[index] >> 24u];
    }
    std::cerr << "[tow2-gelist] " << kind
              << " list=" << psprecomp::hex32(address)
              << " stall=" << psprecomp::hex32(stall)
              << " cb=" << psprecomp::hex32(callback)
              << " words=" << count << " prims=" << prims
              << " term=" << (terminated ? "yes" : "no") << "\n";

    if (prims == 0u || prim_lists >= 6u) return;
    ++prim_lists;
    const std::uint32_t shown = std::min(count, 64u);
    for (std::uint32_t index = 0u; index < shown; ++index) {
        const std::uint32_t word = words[index];
        const std::uint32_t opcode = word >> 24u;
        const std::uint32_t argument = word & 0x00FFFFFFu;
        std::cerr << "[tow2-gelist]   +" << index * 4u << " "
                  << psprecomp::hex32(word) << " op=" << opcode
                  << " arg=" << psprecomp::hex32(argument);
        if (opcode == 0x04u) {
            std::cerr << " prim_type=" << (argument & 7u)
                      << " prim_count=" << (argument >> 16u);
        }
        std::cerr << "\n";
    }
    if (count > shown) {
        std::cerr << "[tow2-gelist]   ... " << (count - shown)
                  << " more words\n";
    }
    std::cerr << "[tow2-gelist]   ops:";
    for (std::uint32_t opcode = 0u; opcode < histogram.size(); ++opcode) {
        if (histogram[opcode] == 0u) continue;
        std::cerr << " " << opcode << "x" << histogram[opcode];
    }
    std::cerr << "\n";
}

// ---------------------------------------------------------------------------
// sceUtility system parameters and the non-interactive savedata dialog
// ---------------------------------------------------------------------------

void get_system_param_int(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t id = ctx.gpr[4];
    const std::uint32_t destination = ctx.gpr[5];
    std::int32_t value = 0;
    switch (id) {
    case 1: value = 1; break; // language: English
    case 2: value = 0; break; // button preference
    case 3: value = 0; break;
    case 4: value = 0; break; // parental level
    case 5: value = 1; break; // 24h time
    case 6: value = 2; break; // DD/MM/YYYY
    case 7: value = 0; break; // timezone
    case 8: value = 0; break; // standard time
    case 9: value = 0; break; // adhoc channel
    case 10: value = 0; break; // WLAN power save
    default:
        ctx.set_gpr(2, 0x80110103u);
        return;
    }
    if (destination == 0u || !runtime.memory().contains(destination, 4u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    runtime.memory().store32(destination, static_cast<std::uint32_t>(value));
    ctx.set_gpr(2, 0u);
}

void get_system_param_string(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t id = ctx.gpr[4];
    const std::uint32_t destination = ctx.gpr[5];
    const std::uint32_t size = ctx.gpr[6];
    if (id != 1u) {
        ctx.set_gpr(2, 0x80110103u);
        return;
    }
    if (destination == 0u || size < 2u || !runtime.memory().contains(destination, size)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    const std::string nickname = "Player";
    std::vector<std::uint8_t> bytes(nickname.begin(), nickname.end());
    bytes.push_back(0u);
    if (bytes.size() > size) bytes.resize(size);
    runtime.memory().copy_in(destination, bytes);
    ctx.set_gpr(2, 0u);
}

} // namespace

void report_threads() {
    g_diagnostics.report_threads();
}

void register_overrides(psprecomp::Runtime &runtime) {
    // Scripted pad/analog input and the opt-in menu button-state trace.
    g_pad_input.register_overrides(runtime,
                                   [] { return g_kernel_core.scheduler().now_us(); });
    g_character_creation.register_overrides(runtime);
    g_diagnostics.register_overrides(runtime);
}

void register_hle(psprecomp::Runtime &runtime, std::uint32_t user_arena_start) {
    g_diagnostics.set_archive_inspector(&features::io::IoFeature::inspect_archive_entry);
    g_diagnostics.register_hooks();
    // Title screen: reserved thread entries, GE draw stub and the
    // movie-ended handoff live in features/tow2_title_screen.cpp.
    g_title_screen.register_hle(runtime);
    g_kernel_core.partitions().reset(user_arena_start);
    g_io.set_module_end(user_arena_start);
    g_diagnostics.run_startup_probes(runtime, user_arena_start);
    g_io.load_libfile_module(runtime,
        runtime.game_root() / "PSP_GAME/USRDIR/module/libfile.prx");
    g_title_screen.set_mount_thread_uid(-1);
    g_kernel_core.initialize_runtime(runtime);

    runtime.register_hle("SysMemUserForUser", 0x7591C7DBu, // sceKernelSetCompiledSdkVersion
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0xEBD5C3E6u, // sceKernelSetCompiledSdkVersion395
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0xF77D77CBu, // sceKernelSetCompilerVersion
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0x13A5ABEFu, // sceKernelPrintf
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t format_pointer = ctx.gpr[4];
            if (format_pointer != 0u && rt.memory().contains(format_pointer, 1u)) {
                std::cerr << "[guest printf] "
                          << rt.memory().read_c_string(format_pointer, 512u) << "\n";
            }
            ctx.set_gpr(2, 0u);
        });

    // Coherent host memory makes cache maintenance a no-op.
    for (const std::uint32_t nid : {0x79D1C3FAu, 0xB435DEC5u, 0xBFA98062u,
                                    0x34B9FA9Eu, 0x3EE30821u}) {
        runtime.register_hle("UtilsForUser", nid,
            [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
                ctx.set_gpr(2, 0u);
            });
    }
    runtime.register_hle("UtilsForUser", 0x37FB5C42u, // sceKernelGetGPI
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("UtilsForUser", 0x91E4F6A7u, // sceKernelLibcClock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_kernel_core.scheduler().now_us()));
        });
    runtime.register_hle("UtilsForUser", 0x27CC57F0u, // sceKernelLibcTime
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(g_kernel_core.scheduler().now_us() / 1000000u);
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 4u))
                rt.memory().store32(ctx.gpr[4], seconds);
            ctx.set_gpr(2, seconds);
        });
    runtime.register_hle("UtilsForUser", 0x71EC4271u, // sceKernelLibcGettimeofday
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(g_kernel_core.scheduler().now_us() / 1000000u);
            const std::uint32_t microseconds =
                static_cast<std::uint32_t>(g_kernel_core.scheduler().now_us() % 1000000u);
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 8u)) {
                rt.memory().store32(ctx.gpr[4], seconds);
                rt.memory().store32(ctx.gpr[4] + 4u, microseconds);
            }
            ctx.set_gpr(2, 0u);
        });

    // Power/clock queries: the field scene polls battery and clock state.
    // Report a healthy, AC-powered PSP.
    runtime.register_hle("scePower", 0xEBD177D6u, // scePower_EBD177D6
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x87440F5Eu, // scePowerIsPowerOnline
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x0AFD0D8Bu, // scePowerIsBatteryExist
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x0AFD0D8Fu, // scePowerIsBatteryExist (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x1E490401u, // scePowerIsBatteryCharging
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x2085D15Du, // scePowerGetBatteryLifePercent
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 100u); });
    runtime.register_hle("scePower", 0x8EFB3FA2u, // scePowerGetBatteryLifeTime
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0xFFFFu); });
    runtime.register_hle("scePower", 0xBD0F34C1u, // scePowerGetBatteryLifeTime (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0xFFFFu); });
    runtime.register_hle("scePower", 0x28E12023u, // scePowerGetBatteryTemp
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 25u); });
    runtime.register_hle("scePower", 0x7E0FC088u, // scePowerGetBatteryTemp (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 25u); });
    runtime.register_hle("scePower", 0x483CE86Bu, // scePowerGetBatteryVolt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 4000u); });
    runtime.register_hle("scePower", 0x28626C43u, // scePowerGetBatteryVolt (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 4000u); });
    runtime.register_hle("scePower", 0xD3075926u, // scePowerIsLowBattery
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x94F5A53Fu, // scePowerGetBatteryRemainCapacity
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1800u); });
    runtime.register_hle("scePower", 0xFD18A0FFu, // scePowerGetBatteryFullCapacity
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1800u); });
    runtime.register_hle("scePower", 0x862AE1A6u, // scePowerGetBatteryElec
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x954A5C9Bu, // scePowerGetBatteryChargeStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xB4432BC8u, // scePowerGetBatteryChargingStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x0442D852u, // scePowerRequestColdReset
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x78A1A796u, // scePowerIsSuspendRequired
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xFDB5BFE9u, // scePowerGetCpuClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 333u); });
    runtime.register_hle("scePower", 0x478FE6F5u, // scePowerGetBusClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 166u); });
    runtime.register_hle("scePower", 0x342061E5u, // scePowerGetCpuClockFrequencyInt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 333u); });
    runtime.register_hle("scePower", 0x9A26D2C4u, // scePowerGetBusClockFrequencyInt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 166u); });
    runtime.register_hle("scePower", 0xADAC1E50u, // scePowerSetClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x737486F2u, // scePowerSetClockFrequency (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x843FBF43u, // scePowerSetCpuClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xB8D7B2E2u, // scePowerSetBusClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x04B7766Eu, // scePowerRegisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xDFA8BAF8u, // scePowerUnregisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    KernelCore::Callbacks kernel_callbacks;
    kernel_callbacks.movie_video_eof = [] { return g_intro_movie.video_eof(); };
    kernel_callbacks.note_thread_deleted =
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
           const std::string &name) {
            g_intro_movie.note_thread_deleted(rt, ctx, name);
        };
    kernel_callbacks.on_sound_thread_deleted =
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            return g_title_screen.on_sound_thread_deleted(rt, ctx);
        };
    kernel_callbacks.on_title_mount_started = [] {
        g_diagnostics.on_title_mount_started();
    };
    kernel_callbacks.title_mount_thread_uid = [] {
        return g_title_screen.mount_thread_uid();
    };
    g_kernel_core.register_hle(runtime, kernel_callbacks);

    // Intro movie: sceDmacMemcpy (movie-frame present) + the full sceMpeg
    // contract live in features/tow2_intro_movie.cpp.
    features::intro_movie::IntroMovieFeature::Callbacks movie_callbacks;
    movie_callbacks.present_count = [] {
        return static_cast<std::uint32_t>(g_present_count);
    };
    movie_callbacks.reset_event_flag = [](psprecomp::Runtime &api,
                                          const std::string &name,
                                          std::uint32_t pattern) {
        return g_kernel_core.objects().reset_named_event_flag(api, name, pattern);
    };
    g_intro_movie.register_hle(runtime, movie_callbacks);

    runtime.register_hle("StdioForUser", 0x172D316Eu, // sceKernelStdout
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("StdioForUser", 0xA6BAB2E9u, // sceKernelStderr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 2u);
        });
    runtime.register_hle("StdioForUser", 0xBDBE0D60u, // sceKernelStdin
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    // ---------------------------------------------------------------------
    // Boot-level GE/display contract.
    //
    // Lists are accepted and reported complete, but no command stream is
    // rasterized yet. Replace the enqueue stubs with the tow-2 GE interpreter
    // in the rendering phase; do not mistake this for working graphics.
    // ---------------------------------------------------------------------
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
            dump_tow2_ge_list(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6],
                              "enqueue");
            ctx.set_gpr(2, tow2::ge_enqueue(rt, ctx.gpr[4], ctx.gpr[5],
                                            ctx.gpr[6]));
        });
    runtime.register_hle("sceGe_user", 0x1C0D95A6u, // sceGeListEnQueueHead
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            dump_tow2_ge_list(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6],
                              "enqueue-head");
            ctx.set_gpr(2, tow2::ge_enqueue_head(rt, ctx.gpr[4], ctx.gpr[5],
                                                 ctx.gpr[6]));
        });
    runtime.register_hle("sceGe_user", 0x03444EB4u, // sceGeListSync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::ge_sync(rt, ctx.gpr[4]);
            fire_ge_callback(rt, ctx);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xB287BD61u, // sceGeDrawSync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::ge_draw_sync(rt);
            fire_ge_callback(rt, ctx);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xE0D68148u, // sceGeListUpdateStallAddr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            tow2::ge_update_stall(ctx.gpr[4], ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xA4FC06A4u, // sceGeSetCallback
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t descriptor = ctx.gpr[4];
            auto &memory = rt.memory();
            if (descriptor != 0u && memory.contains(descriptor, 8u)) {
                g_ge_callback_func = memory.load32(descriptor);
                g_ge_callback_arg = memory.load32(descriptor + 4u);
            }
            std::cerr << "[tow2-ge-cb] set func="
                      << psprecomp::hex32(g_ge_callback_func)
                      << " arg=" << psprecomp::hex32(g_ge_callback_arg)
                      << "\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0x05DB22CEu, // sceGeUnsetCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceGe_user", 0xB448EC0Du, // sceGeBreak
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceGe_user", 0x4C06E472u, // sceGeContinue
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    runtime.register_hle("sceDisplay", 0x0E20F177u, // sceDisplaySetMode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_display_mode = ctx.gpr[4];
            g_display_width = ctx.gpr[5];
            g_display_height = ctx.gpr[6];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x289D82FEu, // sceDisplaySetFrameBuf
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            g_framebuffer = ctx.gpr[4];
            g_framebuffer_stride = ctx.gpr[5];
            g_framebuffer_format = ctx.gpr[6];
            static std::uint64_t presents = 0u;
            ++presents;
            ++g_present_count;
            g_diagnostics.on_frame(rt);
            g_audio.on_frame(rt);
            g_skit.on_frame(rt);
            g_field.on_frame(rt, ctx);
            if (tow2::env_present("PSPRECOMP_TOW2_PRESENT_DIAG") &&
                (presents <= 3u || presents % 240u == 0u)) {
                auto &memory = rt.memory();
                static std::uint32_t container = 0u;
                if (container == 0u) {
                    for (std::uint32_t address = 0x08800000u;
                         address < 0x0A000000u; address += 4u) {
                        if (!memory.contains(address, 4u)) break;
                        if (memory.load32(address) == 0x08C44B08u) {
                            container = address;
                            break;
                        }
                    }
                    std::cerr << "[tow2-sprite] container="
                              << psprecomp::hex32(container) << "\n";
                }
                if (container != 0u &&
                    memory.contains(container + 576u, 5u * 128u)) {
                    std::cerr << "[tow2-sprite] container state +1228="
                              << memory.load32(container + 1228u)
                              << " +1232="
                              << static_cast<unsigned>(
                                     memory.load8(container + 1232u))
                              << " +1233="
                              << static_cast<unsigned>(
                                     memory.load8(container + 1233u))
                              << "\n";
                    for (std::uint32_t index = 0u; index < 5u; ++index) {
                        const std::uint32_t sprite = container + 576u +
                                                     index * 128u;
                        std::cerr << "[tow2-sprite] #" << index
                                  << " vtable="
                                  << psprecomp::hex32(memory.load32(sprite))
                                  << " +16="
                                  << psprecomp::hex32(memory.load32(sprite + 16u))
                                  << " +20="
                                  << psprecomp::hex32(memory.load32(sprite + 20u))
                                  << " +64="
                                  << psprecomp::hex32(memory.load32(sprite + 64u))
                                  << " +68="
                                  << psprecomp::hex32(memory.load32(sprite + 68u))
                                  << " +72="
                                  << psprecomp::hex32(memory.load32(sprite + 72u))
                                  << "\n";
                    }
                }
                const std::uint32_t draw_ctx =
                    memory.contains(0x08D03100u, 4u)
                        ? memory.load32(0x08D03100u) : 0u;
                const std::uint32_t draw_arg =
                    memory.contains(0x08D03194u, 4u)
                        ? memory.load32(0x08D03194u) : 0u;
                const std::uint32_t scene =
                    memory.contains(0x08D9B920u, 8u)
                        ? memory.load32(0x08D9B920u) : 0u;
                const std::uint32_t scene_id =
                    scene != 0u && memory.contains(scene + 4u, 4u)
                        ? memory.load32(scene + 4u) : 0u;
                std::cerr << "[tow2-present] n=" << presents
                          << " fb=" << psprecomp::hex32(g_framebuffer)
                          << " scene=" << psprecomp::hex32(scene)
                          << " id=" << scene_id
                          << " draw_ctx=" << psprecomp::hex32(draw_ctx)
                          << " draw_arg=" << psprecomp::hex32(draw_arg);
                if (draw_ctx != 0u && memory.contains(draw_ctx, 64u)) {
                    std::cerr << " ctx:";
                    for (std::uint32_t word = 0u; word < 8u; ++word) {
                        std::cerr << " "
                                  << psprecomp::hex32(
                                         memory.load32(draw_ctx + word * 4u));
                    }
                }
                std::cerr << "\n";
            }
            tow2::ge_set_framebuffer(rt, g_framebuffer, g_framebuffer_stride,
                                     g_framebuffer_format);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x36CDFADEu, // sceDisplayWaitVblankStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_kernel_core.scheduler().advance_time(16683u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x46F186C3u, // sceDisplayWaitVblankStartCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_kernel_core.scheduler().advance_time(16683u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x8EB9EC49u, // sceDisplayWaitVblankCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_kernel_core.scheduler().advance_time(16683u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x984C27E7u, // sceDisplayWaitVblank
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_kernel_core.scheduler().advance_time(16683u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x9C6EAAD7u, // sceDisplayGetVcount
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t vcount =
                static_cast<std::uint32_t>(g_kernel_core.scheduler().now_us() / 16683u);
            g_intro_movie.observe_vcount(rt, ctx, vcount);
            ctx.set_gpr(2, vcount);
        });
    runtime.register_hle("sceDisplay", 0xDBA6C4C4u, // sceDisplayGetFramePerSec
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.fpr[0] = 59.94f;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0xEEDA2E54u, // sceDisplayGetFrameBuf
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 4u))
                rt.memory().store32(ctx.gpr[4], g_framebuffer);
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], g_framebuffer_stride);
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(ctx.gpr[6], g_framebuffer_format);
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("sceCtrl", 0x1F4011E6u, // sceCtrlSetSamplingMode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceCtrl", 0x1F803938u, // sceCtrlReadBufferPositive
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[4];
            const std::uint32_t count = ctx.gpr[5];
            if (buffer == 0u || count == 0u ||
                !rt.memory().contains(buffer, static_cast<std::size_t>(count) * 16u)) {
                ctx.set_gpr(2, 0u);
                return;
            }
            std::uint32_t buttons = g_pad_input.injected_pad_mask(g_kernel_core.scheduler().now_us());
            if (tow2::env_present("PSPRECOMP_TOW2_CTRL_DIAG")) {
                static std::uint64_t reads = 0u;
                ++reads;
                if (reads <= 16u || reads % 600u == 0u || buttons != 0u) {
                    static std::uint64_t logged = 0u;
                    if (logged++ < 240u) {
                        std::cerr << "[tow2-ctrl] reads=" << reads
                                  << " frame=" << g_present_count
                                  << " t_us=" << g_kernel_core.scheduler().now_us()
                                  << " buttons=" << psprecomp::hex32(buttons)
                                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                                  << "\n";
                    }
                }
            }
            for (std::uint32_t index = 0; index < count; ++index) {
                const std::uint32_t at = buffer + index * 16u;
                rt.memory().zero(at, 16u);
                rt.memory().store32(at, static_cast<std::uint32_t>(g_kernel_core.scheduler().now_us()));
                rt.memory().store32(at + 4u, buttons);
                rt.memory().store32(at + 8u, g_pad_input.injected_analog(g_kernel_core.scheduler().now_us()));
                rt.memory().store32(at + 12u, 0u);
            }
            ctx.set_gpr(2, count);
        });

    g_io.register_hle(runtime);

    runtime.register_hle("sceSuspendForUser", 0xEADB1BD7u, // sceKernelPowerLock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4] == 0u ? 0u : 0x80000107u);
        });
    runtime.register_hle("sceSuspendForUser", 0x3AEE7261u, // sceKernelPowerUnlock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4] == 0u ? 0u : 0x80000107u);
        });
    runtime.register_hle("sceSuspendForUser", 0x090CCB3Fu, // sceKernelPowerTick
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceSuspendForUser", 0x3E0271D3u, // sceKernelVolatileMemLock
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            constexpr std::uint32_t volatile_base = 0x08400000u;
            constexpr std::uint32_t volatile_size = 0x00400000u;
            if (ctx.gpr[4] != 0u) {
                ctx.set_gpr(2, 0x80000107u);
                return;
            }
            if (g_volatile_memory_locked) {
                ctx.set_gpr(2, 0x80000021u);
                return;
            }
            if (!rt.memory().contains(volatile_base, volatile_size) ||
                !rt.memory().contains(ctx.gpr[5], 4u) ||
                !rt.memory().contains(ctx.gpr[6], 4u)) {
                ctx.set_gpr(2, 0x800200D3u);
                return;
            }
            rt.memory().store32(ctx.gpr[5], volatile_base);
            rt.memory().store32(ctx.gpr[6], volatile_size);
            rt.memory().zero(volatile_base, volatile_size);
            g_volatile_memory_locked = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSuspendForUser", 0xA569E425u, // sceKernelVolatileMemUnlock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[4] != 0u) {
                ctx.set_gpr(2, 0x80000107u);
                return;
            }
            if (!g_volatile_memory_locked) {
                ctx.set_gpr(2, 0x800201AEu);
                return;
            }
            g_volatile_memory_locked = false;
            ctx.set_gpr(2, 0u);
        });

    g_audio.register_hle(runtime);

    runtime.register_hle("sceUtility", 0x2A2B3DE0u, // sceUtilityLoadModule
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUtility", 0xE49BFE92u, // sceUtilityUnloadModule
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUtility", 0xA5DA2406u, // sceUtilityGetSystemParamInt
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_system_param_int(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x34B78343u, // sceUtilityGetSystemParamString
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_system_param_string(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x50C4CD57u, // sceUtilitySavedataInitStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // The loader treats SHUTDOWN (3) as the completed-dialog state.
            g_savedata_status = 3;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x8874DBE0u, // sceUtilitySavedataGetStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_savedata_status));
        });
    runtime.register_hle("sceUtility", 0xD4B95FFBu, // sceUtilitySavedataUpdate
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_savedata_status = 0;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x9790B33Cu, // sceUtilitySavedataShutdownStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_savedata_status = 0;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0xF6269B82u, // sceUtilityOskInitStart
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            g_osk_params = ctx.gpr[4];
            g_osk_status = 2; // PSP_UTILITY_DIALOG_VISIBLE
            if (g_osk_params != 0u &&
                rt.memory().contains(g_osk_params, 0x40u)) {
                rt.memory().store32(g_osk_params + 0x1Cu, 0u); // base.result
                rt.memory().store32(g_osk_params + 0x38u, 3u); // visible
                const std::uint32_t data =
                    rt.memory().load32(g_osk_params + 0x34u);
                if (data != 0u && rt.memory().contains(data, 0x34u)) {
                    const std::uint32_t initial =
                        rt.memory().load32(data + 32u);
                    const std::uint32_t output =
                        rt.memory().load32(data + 40u);
                    const std::uint32_t limit =
                        rt.memory().load32(data + 48u);
                    std::uint32_t length = 0u;
                    if (initial != 0u && rt.memory().contains(initial, 2u)) {
                        while (length < 31u &&
                               rt.memory().contains(initial + length * 2u, 2u) &&
                               rt.memory().load16(initial + length * 2u) != 0u)
                            ++length;
                    }
                    if (length == 0u) {
                        const char default_name[] = "Radiant";
                        if (output != 0u && limit > 0u &&
                            rt.memory().contains(
                                output, static_cast<std::size_t>(limit) * 2u)) {
                            const std::uint32_t count = std::min<std::uint32_t>(
                                limit - 1u, sizeof(default_name) - 1u);
                            for (std::uint32_t index = 0u; index < count; ++index)
                                rt.memory().store16(
                                    output + index * 2u,
                                    static_cast<std::uint16_t>(default_name[index]));
                            rt.memory().store16(output + count * 2u, 0u);
                            length = count;
                        }
                    } else if (output != 0u && limit > 0u &&
                               rt.memory().contains(
                                   output, static_cast<std::size_t>(limit) * 2u)) {
                        length = std::min(length, limit - 1u);
                        for (std::uint32_t index = 0u; index < length; ++index)
                            rt.memory().store16(
                                output + index * 2u,
                                rt.memory().load16(initial + index * 2u));
                        rt.memory().store16(output + length * 2u, 0u);
                    }
                    rt.memory().store32(data + 44u, 2u); // OSK_RESULT_CHANGED
                }
            }
            if (tow2::env_present("PSPRECOMP_TOW2_OSK_DIAG"))
                std::cerr << "[tow2-osk] init params="
                          << psprecomp::hex32(g_osk_params)
                          << " -> visible\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x4B85C861u, // sceUtilityOskUpdate
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            // The game's OSK loop handles QUIT (3), then ShutdownStart, then
            // NONE (0). FINISHED (4) does not advance that loop.
            g_osk_status = 3;
            if (g_osk_params != 0u &&
                rt.memory().contains(g_osk_params, 0x40u))
                rt.memory().store32(g_osk_params + 0x38u, 4u); // quit
            if (tow2::env_present("PSPRECOMP_TOW2_OSK_DIAG"))
                std::cerr << "[tow2-osk] update -> quit\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0xF3F76017u, // sceUtilityOskGetStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (tow2::env_present("PSPRECOMP_TOW2_OSK_DIAG")) {
                static std::uint32_t gets = 0u;
                if (gets++ < 32u)
                    std::cerr << "[tow2-osk] status -> " << g_osk_status
                              << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_osk_status));
        });
    runtime.register_hle("sceUtility", 0x3DFAEBA9u, // sceUtilityOskShutdownStart
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (g_osk_params != 0u &&
                rt.memory().contains(g_osk_params, 0x40u))
                rt.memory().store32(g_osk_params + 0x38u, 5u); // finished
            g_osk_status = 0;
            if (tow2::env_present("PSPRECOMP_TOW2_OSK_DIAG"))
                std::cerr << "[tow2-osk] shutdown\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x5D5FCB91u, // sceUtilityOskGetSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("sceOpenPSID", 0xC69BEBCEu, // sceOpenPSIDGetOpenPSID
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t pointer = ctx.gpr[4];
            if (pointer != 0u && rt.memory().contains(pointer, 16u)) {
                rt.memory().zero(pointer, 16u);
            }
            ctx.set_gpr(2, 0u);
        });

    g_libfont.register_hle(runtime);

    runtime.register_hle("scePower", 0x04B7766Eu, // scePowerRegisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("scePower", 0xDFA8BAF8u, // scePowerUnregisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("LoadExecForUser", 0x4AC57943u, // sceKernelRegisterExitCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("LoadExecForUser", 0x05572A5Fu, // sceKernelExitGame
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &) {
            rt.stop("sceKernelExitGame");
        });

    const std::uint64_t interval = g_kernel_core.install_starvation_hook();

    std::cout << "[tow2] scheduler and kernel objects initialized"
              << " (timeslice=" << interval << ")\n";
}

} // namespace tow2
