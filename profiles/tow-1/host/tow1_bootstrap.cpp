// Shared profile bootstrap for the Windows and Switch ToW1 executables.
// Loads the guest EBOOT ELF at 0x08804000, relocates it, reserves the module
// stack, registers generated AOT functions + HLE handlers + overrides, then
// enters the runtime event loop and reports shutdown state.
//
// Diagnostics live below as pre-dispatch/pre-chained hooks gated by
// environment variables, all read through tow1_env.hpp:
//   PSPRECOMP_TOW1_WATCHDOG_SECONDS     dump thread state after N seconds
//   PSPRECOMP_TOW1_FORCE_TOWN_AT_PRESENT invoke the Town task after OSK at N
//   PSPRECOMP_TOW1_REQUEST_TASK_AT_PRESENT / _INDEX
//                                       set the guest task-request slot at N
//   PSPRECOMP_TOW1_PC_TRACE             log selected title/movie PC hits
//   PSPRECOMP_TOW1_FORCE_TITLE_NODE     title node visibility probe hook
//   PSPRECOMP_TOW1_TRANSITION_DUMP      dump title transition state at exit
// The title node force and transition dump live in the title screen feature;
// the post-OSK town/task probes live in the field/town feature module.
#include "tow1_bootstrap.hpp"
#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"
#include "psprecomp/runtime.hpp"
#include "tow1_env.hpp"
#include "features/tow1_field_town.hpp"
#include "features/tow1_title_screen.hpp"
#include "tow1_hle.h"
#include "tow1_audio.hpp"
#include "tow1_ge.hpp"
#include "tow1_window.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <chrono>
#include <limits>
#include <string>
#include <thread>

#if defined(__SWITCH__)
#include <switch.h>
#endif

namespace tow1 {
namespace {

// The opening movie alone runs 104 s at real time and consumes ~180M guest
// dispatches before the title/title-menu path is reached.  The old 10M default
// stopped mid-movie at the movie loop (0x08B1AEA8); keep enough headroom for
// the full title sequence.
constexpr std::uint64_t kDefaultMaxDispatches = 1'000'000'000ull;

#if defined(__SWITCH__)
Thread g_watchdog_thread{};
alignas(0x1000) std::uint8_t g_watchdog_stack[0x4000];
std::uint64_t g_watchdog_ns = 0;

void watchdog_entry(void *) {
    svcSleepThread(g_watchdog_ns);
    std::cerr << "[tow1-watchdog] elapsed; dumping thread state\n" << std::flush;
    report_threads();
    std::cerr.flush();
    std::exit(0);
}
#endif

psprecomp::Runtime *g_runtime_for_exit_report = nullptr;

void trace_pc(std::uint32_t before) {
    struct Entry {
        const char *name;
        std::uint32_t pc;
        std::uint32_t limit;
    };
    static const Entry entries[] = {
        {"title_task_08821658", 0x08821658u, 12u},
        {"title_setup_088216AC", 0x088216ACu, 12u},
        {"ge_setup_08B0C484", 0x08B0C484u, 12u},
        {"scene_draw_08B0B980", 0x08B0B980u, 12u},
        {"drawer_08B1479C", 0x08B1479Cu, 12u},
        {"font_flush_08B1F17C", 0x08B1F17Cu, 12u},
        {"movie_init_08B10540", 0x08B10540u, 12u},
    };
    static std::uint32_t counts[sizeof(entries) / sizeof(entries[0])] = {};
    static std::uint32_t last_present[sizeof(entries) / sizeof(entries[0])] = {};
    const std::uint32_t present = window_post_osk_present_count();
    for (std::size_t index = 0u; index < sizeof(entries) / sizeof(entries[0]); ++index) {
        if (before == entries[index].pc &&
            (counts[index] == 0u || present >= last_present[index] + 60u) &&
            counts[index] < 200u) {
            ++counts[index];
            last_present[index] = present;
            std::cerr << "[tow1-trace] " << entries[index].name
                      << " hit=" << counts[index]
                      << " present=" << present
                      << "\n" << std::flush;
        }
    }
}

void trace_pre_dispatch(psprecomp::Runtime &, psprecomp::AllegrexContext &,
                        std::uint32_t before, std::int32_t) {
    trace_pc(before);
}

void trace_pre_chained(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &,
                       std::uint32_t target, std::uint32_t) {
    // The title node force is owned by the title screen feature; this trace
    // hook only forwards the title renderer entry point to it.
    if (target == 0x08B0C484u &&
        tow1::env_present("PSPRECOMP_TOW1_FORCE_TITLE_NODE")) {
        features::title_screen::TitleScreenFeature::force_title_node(runtime);
    }
    trace_pc(target);
}

} // namespace

std::uint64_t parse_dispatches(const char *text) {
    if (text == nullptr || *text == '\0') return kDefaultMaxDispatches;
    errno = 0;
    char *end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 0);
    if (errno == ERANGE || end == text || *end != '\0' || parsed == 0u) {
        throw psprecomp::Error(std::string("Invalid dispatch cap: ") + text);
    }
    return static_cast<std::uint64_t>(parsed);
}

int run(const std::filesystem::path &executable,
        const std::filesystem::path &game_root,
        std::uint64_t max_dispatches) {
    try {
        // newlib's std::filesystem can report an error for devoptab paths even
        // when the file is readable, so only fail when the file is definitely
        // missing (no error) rather than on an unsupported stat call.
        std::error_code file_error;
        const bool executable_is_file =
            std::filesystem::is_regular_file(executable, file_error);
        if (!executable_is_file && !file_error) {
            throw psprecomp::Error("EBOOT not found: " + executable.string());
        }

        psprecomp::Elf32Image elf = psprecomp::Elf32Image::from_file(executable);
        psprecomp::Runtime runtime(32u * 1024u * 1024u);
        g_runtime_for_exit_report = &runtime;
        std::atexit([] {
            if (g_runtime_for_exit_report != nullptr) {
                g_runtime_for_exit_report->report_hle_histogram();
            }
        });
        runtime.set_game_root(game_root);

        if (const char *watchdog_text =
                tow1::env_value("PSPRECOMP_TOW1_WATCHDOG_SECONDS");
            watchdog_text != nullptr && *watchdog_text != '\0') {
            const unsigned long long seconds =
                std::strtoull(watchdog_text, nullptr, 0);
            if (seconds != 0u) {
#if defined(__SWITCH__)
                // libnx thread with a static stack: creating std::thread this
                // early on the console crashes before the runtime starts.
                g_watchdog_ns = static_cast<std::uint64_t>(seconds) * 1'000'000'000ull;
                const Result created = threadCreate(&g_watchdog_thread, watchdog_entry, nullptr,
                                                    g_watchdog_stack, sizeof(g_watchdog_stack),
                                                    0x2C, -2);
                std::fprintf(stderr, "[tow1-watchdog] create rc=0x%08X\n", created);
                if (R_SUCCEEDED(created)) {
                    const Result started = threadStart(&g_watchdog_thread);
                    std::fprintf(stderr, "[tow1-watchdog] start rc=0x%08X\n", started);
                }
#else
                std::thread([seconds] {
                    std::this_thread::sleep_for(std::chrono::seconds(seconds));
                    std::cerr << "[tow1-watchdog] elapsed; dumping thread state\n"
                              << std::flush;
                    report_threads();
                    // The scheduler record only holds each thread's PC at its
                    // last boundary; a chained guest spin loop keeps running
                    // past that.  Sample the live CPU PC so the dump shows where
                    // the guest actually is.
                    if (g_runtime_for_exit_report != nullptr) {
                        for (int sample = 0; sample < 5; ++sample) {
                            std::cerr << "[tow1-watchdog] live_pc="
                                      << psprecomp::hex32(
                                             g_runtime_for_exit_report->cpu().pc)
                                      << " dispatch_pc="
                                      << psprecomp::hex32(
                                             psprecomp::runtime_dispatch_pc())
                                      << "\n" << std::flush;
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        }
                        auto &memory = g_runtime_for_exit_report->memory();
                        const auto word = [&memory](std::uint32_t at) {
                            return memory.contains(at, 4u) ? memory.load32(at) : 0u;
                        };
                        std::cerr
                            << "[tow1-watchdog] state movie_flag="
                            << psprecomp::hex32(word(0x08E0C2A4u))
                            << " sound_uid=" << word(0x08DB1F74u)
                            << " task=" << psprecomp::hex32(word(0x08D42228u))
                            << " scene_cb="
                            << psprecomp::hex32(word(0x08E136E4u + 4u)) << ","
                            << psprecomp::hex32(word(0x08E136E4u + 12u)) << "\n"
                            << std::flush;
                        std::cerr << "[tow1-watchdog] list08E0F740";
                        for (std::uint32_t offset = 0u; offset < 256u; offset += 4u)
                            std::cerr << " " << psprecomp::hex32(
                                word(0x08E0F740u + offset));
                        std::cerr << "\n" << std::flush;
                        std::cerr << "[tow1-watchdog] tex08FD45C0";
                        for (std::uint32_t offset = 0u; offset < 32u; offset += 4u)
                            std::cerr << " " << psprecomp::hex32(
                                word(0x08FD45C0u + offset));
                        std::cerr << "\n[tow1-watchdog] clut08FF4400";
                        for (std::uint32_t offset = 0u; offset < 16u; offset += 4u)
                            std::cerr << " " << psprecomp::hex32(
                                word(0x08FF4400u + offset));
                        std::cerr << "\n" << std::flush;
                        std::cerr << "[tow1-watchdog] sub084A0000";
                        for (std::uint32_t offset = 0u; offset < 0x238u; offset += 4u)
                            std::cerr << " " << psprecomp::hex32(
                                word(0x084A0000u + offset));
                        std::cerr << "\n" << std::flush;
                        const std::uint32_t texbuf = word(0x084A0208u);
                        const std::uint32_t texaddr_word = word(0x084A020Cu);
                        const std::uint32_t clut_word = word(0x084A0220u);
                        const std::uint32_t tex = (texaddr_word & 0x00FFFFF0u) |
                            (((texbuf & 0x00FFFFFFu) << 8u) & 0x0F000000u);
                        const std::uint32_t clut = (clut_word & 0x00FFFFFFu) | 0x08000000u;
                        std::cerr << "[tow1-watchdog] logo tex_word="
                                  << psprecomp::hex32(texaddr_word)
                                  << " tex=" << psprecomp::hex32(tex)
                                  << " tex0=" << psprecomp::hex32(word(tex))
                                  << " tex4=" << psprecomp::hex32(word(tex + 4u))
                                  << " clut_word=" << psprecomp::hex32(clut_word)
                                  << " clut=" << psprecomp::hex32(clut)
                                  << " clut0=" << psprecomp::hex32(word(clut))
                                  << " prim238=" << psprecomp::hex32(word(0x084A0238u))
                                  << "\n" << std::flush;
                    }
                    std::cerr.flush();
                    std::exit(0);
                }).detach();
#endif
            }
        }

        const auto relocations = elf.load_and_relocate(
            runtime.memory(), psprecomp::kDefaultPspUserLoadBase);
        if (relocations.unsupported != 0u || relocations.invalid != 0u) {
            throw psprecomp::Error(
                "Relocation gate failed: " + std::to_string(relocations.unsupported) +
                " unsupported, " + std::to_string(relocations.invalid) + " invalid");
        }

        const auto module = elf.find_module_info(
            runtime.memory(), psprecomp::kDefaultPspUserLoadBase);
        if (!module) {
            throw psprecomp::Error("PSP module info not found after relocation");
        }
        runtime.cpu().set_gpr(28, module->gp);

        std::uint64_t image_end = 0u;
        for (std::size_t index = 0; index < elf.segments().size(); ++index) {
            const auto &segment = elf.segments()[index];
            if (segment.type != 1u) continue; // PT_LOAD
            const std::uint64_t start = elf.segment_runtime_address(
                index, psprecomp::kDefaultPspUserLoadBase);
            image_end = std::max(image_end, start + segment.memory_size);
        }
        if (image_end == 0u || image_end > 0x0A000000ull) {
            throw psprecomp::Error("Invalid PSP ELF load image extent");
        }
        const std::uint32_t user_arena_start =
            static_cast<std::uint32_t>((image_end + 0xFFu) & ~0xFFull);

        // Reserve the loader/module_start stack at the top of PSP user RAM.
        // Without this the first generated prologue subtracts from sp=0 and
        // faults before any guest code can run. This must happen before the
        // scheduler records the module thread.
        constexpr std::uint32_t kUserRamTop = 0x0A000000u;
        constexpr std::uint32_t kModuleStackSize = 0x10000u;
        const std::uint32_t stack_bottom = kUserRamTop - kModuleStackSize;
        if (!runtime.memory().contains(stack_bottom, kModuleStackSize)) {
            throw psprecomp::Error("Module stack falls outside PSP user RAM");
        }
        runtime.memory().zero(stack_bottom, kModuleStackSize);
        const std::uint32_t kernel_context = kUserRamTop - 0x100u;
        runtime.cpu().set_gpr(26, kernel_context); // k0
        runtime.cpu().set_gpr(29, kernel_context); // sp
        runtime.cpu().set_gpr(30, kernel_context); // fp

        register_hle(runtime, user_arena_start);
        psprecomp::register_generated_functions(runtime);

        if (runtime.function_count() == 0u) {
            throw psprecomp::Error("No generated functions registered");
        }

        // Entry-state convention used by the working profile: no caller frame,
        // no arguments. module_start takes it from there.
        runtime.cpu().set_gpr(31, 0u);
        runtime.cpu().set_gpr(4, 0u);
        runtime.cpu().set_gpr(5, 0u);

        std::error_code root_error;
        const bool game_root_exists =
            std::filesystem::exists(runtime.game_root(), root_error);
        std::cout << "Tow1Native PSP bootstrap\n"
                  << "Executable: " << executable.string() << "\n"
                  << "Game root:  " << runtime.game_root().string()
                  << (game_root_exists || root_error ? "" : " (missing)") << "\n"
                  << "Entry:      " << psprecomp::hex32(elf.runtime_entry()) << "\n"
                  << "Module:     " << module->name << "\n"
                  << "gp:         " << psprecomp::hex32(module->gp) << "\n"
                  << "Relocs:     " << relocations.total << " (invalid "
                  << relocations.invalid << ", unsupported "
                  << relocations.unsupported << ")\n"
                  << "Functions:  " << runtime.function_count() << "\n"
                  << "Dispatch cap: " << max_dispatches << std::endl;

        // Field/town task probes (FORCE_TOWN_AT_PRESENT, REQUEST_TASK_*) are
        // armed by the field/town feature at this bootstrap boundary.
        features::field_town::FieldTownFeature::instance().arm_bootstrap_hooks(runtime);
        if (tow1::env_present("PSPRECOMP_TOW1_PC_TRACE") ||
            tow1::env_present("PSPRECOMP_TOW1_FORCE_TITLE_NODE")) {
            psprecomp::set_runtime_pre_dispatch_hook(&trace_pre_dispatch);
            psprecomp::set_runtime_pre_chained_call_hook(&trace_pre_chained);
            std::cerr << "[tow1-trace] armed\n";
        }
        window_start();
        runtime.run(elf.runtime_entry(), max_dispatches);
        tow1::audio::stop();
        ge_shutdown();

        psprecomp::report_counted_pcs();
        // Title transition dump (title task/GE/texture/archive state) is owned
        // by the title feature and only runs when TRANSITION_DUMP is set.
        features::title_screen::TitleScreenFeature::dump_transition_state(runtime);
        report_threads();
        std::cout << "Runtime stopped: " << runtime.stop_reason() << "\n";
        runtime.report_hle_histogram();
        g_runtime_for_exit_report = nullptr;
        return runtime.stop_reason().empty() ? 0 : 4;
    } catch (const std::exception &e) {
        tow1::audio::stop();
        g_runtime_for_exit_report = nullptr;
        std::cerr << "Tow1Native error: " << e.what() << "\n";
        report_threads();
        return 1;
    }
}

} // namespace tow1
