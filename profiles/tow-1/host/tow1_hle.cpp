#include "tow1_hle.h"
#include "tow1_env.hpp"
#include "features/tow1_audio_atrac3plus.hpp"
#include "features/tow1_audio_common.hpp"
#include "features/tow1_audio_sas.hpp"
#include "features/tow1_audio_sce.hpp"
#include "features/tow1_character_creation.hpp"
#include "features/tow1_font.hpp"
#include "features/tow1_ge_hle.hpp"
#include "features/tow1_intro_movie.hpp"
#include "features/tow1_io.hpp"
#include "features/tow1_kernel_objects.hpp"
#include "features/tow1_pad_input.hpp"
#include "features/tow1_scheduler.hpp"
#include "features/tow1_title_screen.hpp"
#include "tow1_ge.hpp"
#include "tow1_window.hpp"
#include "tow1_hostfont.hpp"
#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// ============================================================================
// ToW1 HLE core
// ============================================================================
//
// This translation unit is the composition root for the host-side PSP emulation
// of Tales of the World: Radiant Mythology (tow-1). It owns one instance of
// each feature class, wires their explicit callbacks together, registers the
// small remaining core imports and hosts the heap/archive diagnostics:
//
//   * remaining core imports: sceCtrl/sceWlan, Stdio, scePower/PowerLock,
//     LoadExecForUser exit, sceImpose, sceUtility MsgDialog/Savedata and
//     module load/unload utility stubs;
//   * heap/archive diagnostic hooks (HEAP_DIAG) that inspect guest heap and
//     archive object structures without changing emulation behavior;
//   * shutdown reports (threads/kernel objects/open files/movie summary).
//
// Feature modules under host/features/ (each exposes a class with private
// state; the core owns one instance of each):
//   tow1_scheduler.{hpp,cpp}          cooperative thread scheduler, ready/delay
//                                     ordering, thread HLE, clock imports,
//                                     starvation vblank model.
//   tow1_kernel_objects.{hpp,cpp}     partitions, FPL pools, semaphores,
//                                     mutexes, event flags, mailboxes,
//                                     callbacks, volatile memory HLE.
//   tow1_io.{hpp,cpp}                 IoFileMgr, raw UMD disc device, module
//                                     manager and sceUmdUser stubs.
//   tow1_font.{hpp,cpp}               sceLibFont HLE backed by host glyphs.
//   tow1_ge_hle.{hpp,cpp}             sceGe_user/sceDisplay HLE, vblank clock,
//                                     framebuffer state and GE list dumps.
//   tow1_audio_common.{hpp,cpp}       shared host audio start/pacing helper.
//   tow1_audio_sce.{hpp,cpp}          sceAudio eight-channel output feature.
//   tow1_audio_sas.{hpp,cpp}          sceSasCore VAG/ADSR synth feature.
//   tow1_audio_atrac3plus.{hpp,cpp}   sceAtrac3plus in-game stream feature.
//   tow1_character_creation.{hpp,cpp} non-interactive OSK and system params.
//   tow1_field_town.{hpp,cpp}         field/town task probes and frame
//                                     observers (AUTO_GUILD, SCENE_DIAG).
//   tow1_title_screen.{hpp,cpp}       title PPT/loader diagnostics, title node
//                                     force, TITLE_GE gate, transition dump.
//   tow1_intro_movie.{hpp,cpp}        opening-movie PSMF/ATRAC decode, sceMpeg
//                                     HLE, ringbuffer/AU model and skip.
//   tow1_pad_input.{hpp,cpp}          PAD_SCRIPT input, PRESS_START/MENU_BUTTON
//                                     auto sequence, POST_OSK input schedules.
// Shared helper: tow1_env.hpp (getenv_s wrapper).
//
// Naming and diagnostics conventions:
//   * g_* variables are mutable host state; k* are compile-time constants.
//   * Guest addresses are written in hex with the 0x08.../0x09... PSP user RAM
//     layout; a comment beside an address says what the game stores there.
//   * HLE handlers receive guest arguments in ctx.gpr[4..] and write the
//     return value to ctx.gpr[2] (v0), matching the MIPS o32 ABI.
//   * Diagnostic environment variables are read through tow1::env_present /
//     tow1::env_value. They only gate stderr logging or optional models and
//     never change behavior unless the name says so.
//
// Entry points called from tow1_bootstrap.cpp:
//   register_hle()        wires features and installs all NID handlers.
//   report_threads()      prints the shutdown scheduler/kernel/io state.

namespace tow1 {
namespace {

// Host feature instances owned by this HLE core. All feature state lives inside
// these instances and is configured in register_hle() before the runtime starts.
features::scheduler::SchedulerFeature g_scheduler;
features::kernel_objects::KernelObjectsFeature g_kernel_objects;
features::audio_common::AudioHost g_audio_host;
features::audio_sce::SceAudioFeature g_sce_audio;
features::audio_sas::SasAudioFeature g_sas_audio;
features::audio_atrac3plus::Atrac3PlusFeature g_atrac3plus;
features::character_creation::CharacterCreationFeature g_character_creation;
features::io_file::IoFileMgrFeature g_io;
features::font::LibFontFeature g_font;
features::ge_hle::GeHleFeature g_ge_hle;
features::pad_input::PadInputFeature g_pad_input;
features::intro_movie::IntroMovieFeature g_intro_movie;
features::title_screen::TitleScreenFeature g_title_screen;

// sceUtility dialog status words shared by the HLE handlers:
//   g_savedata_status / g_msgdialog_status - current dialog state machine
//       values (0 NONE, 3 SHUTDOWN, 4 FINISHED); OSK state lives in the
//       CharacterCreationFeature.
std::int32_t g_savedata_status = 0;
std::int32_t g_msgdialog_status = 0;

bool heap_diag() {
    static const bool enabled = env_present("PSPRECOMP_TOW1_HEAP_DIAG");
    return enabled;
}

// Guest addresses used by the heap/archive diagnostic hooks. Resolved from the
// game's own code/globals:
//   0x08E0F840  game heap descriptor (first block pointer at +8, limit +0x10,
//               alignment +0x18, mask +0x1C)
//   0x08E0F860  MemoryMutex guarding that heap
//   0x08B254D8  guest heap allocator (a0=heap, a1=size)
//   0x08B255F4  guest heap split helper
//   0x08AFB130  archive file size reader; 0x08AFB3B8 copy; 0x08B062F8 open
//   0x08B6E440  newlib _getreent; 0x08E18510 reent table; 0x08DB24E8 impure ptr
constexpr std::uint32_t kGameHeap = 0x08E0F840u;
constexpr std::uint32_t kGameHeapMutex = 0x08E0F860u;
constexpr std::uint32_t kGameHeapAlloc = 0x08B254D8u;
constexpr std::uint32_t kGameHeapSplit = 0x08B255F4u;
constexpr std::uint32_t kArchiveFileSize = 0x08AFB130u;
constexpr std::uint32_t kArchiveFileCopy = 0x08AFB3B8u;
constexpr std::uint32_t kArchiveFileOpen = 0x08B062F8u;
constexpr std::uint32_t kNewlibGetReent = 0x08B6E440u;
constexpr std::uint32_t kNewlibReentTable = 0x08E18510u;
constexpr std::uint32_t kNewlibImpurePtr = 0x08DB24E8u;
// Heap diagnostic counters/last-call values.
std::uint32_t g_heap_diag_calls = 0u;
std::uint32_t g_heap_diag_last_heap = 0u;
std::uint32_t g_heap_diag_last_size = 0u;
std::uint32_t g_last_archive_open_path = 0u;

void dump_heap(psprecomp::Runtime &rt, const char *phase, std::uint32_t heap,
               std::uint32_t request) {
    auto &memory = rt.memory();
    std::cerr << "[tow1-heap] " << phase
              << " uid=" << g_scheduler.current_uid()
              << " name=\"" << g_scheduler.current_thread_name()
              << "\" heap=" << psprecomp::hex32(heap)
              << " request=" << request;
    if (heap == 0u || !memory.contains(heap, 0x20u)) {
        std::cerr << " (invalid descriptor)\n";
        return;
    }
    const std::uint32_t first = memory.load32(heap + 8u);
    std::cerr << " first=" << psprecomp::hex32(first)
              << " limit=" << psprecomp::hex32(memory.load32(heap + 0x10u))
              << " align=" << psprecomp::hex32(memory.load32(heap + 0x18u))
              << " mask=" << psprecomp::hex32(memory.load32(heap + 0x1Cu))
              << " mutex=" << psprecomp::hex32(memory.load32(kGameHeapMutex))
              << "\n";

    std::uint32_t block = first;
    for (std::uint32_t index = 0u; block != 0u && index < 32u; ++index) {
        if (!memory.contains(block, 16u)) {
            std::cerr << "[tow1-heap]   block=" << psprecomp::hex32(block)
                      << " (outside guest memory)\n";
            break;
        }
        const std::uint32_t size = memory.load32(block);
        const std::uint32_t end = memory.load32(block + 4u);
        const std::uint32_t prev = memory.load32(block + 8u);
        const std::uint32_t next = memory.load32(block + 12u);
        std::cerr << "[tow1-heap]   [" << index << "] block=" << psprecomp::hex32(block)
                  << " size=" << psprecomp::hex32(size)
                  << " end=" << psprecomp::hex32(end)
                  << " prev=" << psprecomp::hex32(prev)
                  << " next=" << psprecomp::hex32(next) << "\n";
        if (next == block) break;
        block = next;
    }
}

void dump_file_object(psprecomp::Runtime &rt, std::uint32_t reader) {
    auto &memory = rt.memory();
    if (reader == 0u || !memory.contains(reader, 8u)) {
        std::cerr << "[tow1-archive] reader=" << psprecomp::hex32(reader)
                  << " (invalid)\n";
        return;
    }
    const std::uint32_t file = memory.load32(reader + 4u);
    if (file == 0u || !memory.contains(file, 0x20u)) {
        std::cerr << "[tow1-archive] reader=" << psprecomp::hex32(reader)
                  << " file=" << psprecomp::hex32(file) << " (invalid)\n";
        return;
    }
    const std::uint32_t vtable = memory.load32(file);
    std::cerr << "[tow1-archive] reader=" << psprecomp::hex32(reader)
              << " file=" << psprecomp::hex32(file)
              << " vtable=" << psprecomp::hex32(vtable) << "\n";
    if (memory.contains(vtable, 32u)) {
        std::cerr << "[tow1-archive]   vtable:";
        for (std::uint32_t index = 0u; index < 8u; ++index)
            std::cerr << " " << psprecomp::hex32(memory.load32(vtable + index * 4u));
        std::cerr << "\n";
    }
    for (std::uint32_t offset = 0u; offset < 0x20u; offset += 16u) {
        std::cerr << "[tow1-archive]   file+" << psprecomp::hex32(offset) << ":";
        for (std::uint32_t word = 0u; word < 16u; word += 4u)
            std::cerr << " " << psprecomp::hex32(memory.load32(file + offset + word));
        std::cerr << "\n";
    }
    if (memory.contains(file + 0xF0u, 0x40u)) {
        for (std::uint32_t offset = 0xF0u; offset < 0x130u; offset += 16u) {
            std::cerr << "[tow1-archive]   file+" << psprecomp::hex32(offset) << ":";
            for (std::uint32_t word = 0u; word < 16u; word += 4u)
                std::cerr << " " << psprecomp::hex32(memory.load32(file + offset + word));
            std::cerr << "\n";
        }
    }
}

void heap_pre_chained(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
                      std::uint32_t target_pc, std::uint32_t) {
    if (!heap_diag()) return;
    if (target_pc == kArchiveFileCopy || target_pc == kArchiveFileSize) {
        const char *kind = target_pc == kArchiveFileCopy ? "copy" : "size";
        std::cerr << "[tow1-archive] " << kind
                  << " reader=" << psprecomp::hex32(ctx.gpr[4])
                  << " dest=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
        dump_file_object(rt, ctx.gpr[4]);
        return;
    }
    if (target_pc == kNewlibGetReent) {
        auto &memory = rt.memory();
        const std::uint32_t k0 = ctx.gpr[26];
        const std::uint32_t module_info =
            k0 != 0u && memory.contains(k0 + 4u, 4u) ? memory.load32(k0 + 4u) : 0u;
        const std::uint32_t module_id =
            module_info != 0u && memory.contains(module_info + 0x37Cu, 4u)
                ? memory.load32(module_info + 0x37Cu) : 0u;
        const std::uint32_t table_head =
            memory.contains(kNewlibReentTable, 4u)
                ? memory.load32(kNewlibReentTable) : 0u;
        std::cerr << "[tow1-reent] k0=" << psprecomp::hex32(k0)
                  << " module_info=" << psprecomp::hex32(module_info)
                  << " module_id=" << psprecomp::hex32(module_id)
                  << " table=" << psprecomp::hex32(table_head)
                  << " impure=" << psprecomp::hex32(
                         memory.contains(kNewlibImpurePtr, 4u)
                             ? memory.load32(kNewlibImpurePtr) : 0u)
                  << "\n";
        return;
    }
    if (target_pc == kArchiveFileOpen) {
        g_last_archive_open_path = ctx.gpr[5];
        std::string path;
        if (g_last_archive_open_path != 0u &&
            rt.memory().contains(g_last_archive_open_path, 1u))
            path = rt.memory().read_c_string(g_last_archive_open_path, 256u);
        std::cerr << "[tow1-archive] open path="
                  << psprecomp::hex32(g_last_archive_open_path)
                  << " \"" << path << "\"\n";
        return;
    }
    if (target_pc != kGameHeapAlloc) return;
    ++g_heap_diag_calls;
    g_heap_diag_last_heap = ctx.gpr[4];
    g_heap_diag_last_size = ctx.gpr[5];
    if (g_heap_diag_calls <= 64u || ctx.gpr[5] == 196u)
        dump_heap(rt, "alloc", ctx.gpr[4], ctx.gpr[5]);
}

void heap_post_chained(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
                       std::uint32_t target_pc, std::uint32_t) {
    if (!heap_diag()) return;
    if (target_pc == kArchiveFileSize) {
        std::cerr << "[tow1-archive] size result=" << psprecomp::hex32(ctx.gpr[2])
                  << " (" << ctx.gpr[2] << ")\n";
        return;
    }
    if (target_pc == kArchiveFileCopy) {
        std::cerr << "[tow1-archive] copy done dest=" << psprecomp::hex32(ctx.gpr[4])
                  << " first=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
        return;
    }
    if (target_pc == kArchiveFileOpen) {
        std::string path;
        if (g_last_archive_open_path != 0u &&
            rt.memory().contains(g_last_archive_open_path, 1u))
            path = rt.memory().read_c_string(g_last_archive_open_path, 256u);
        std::cerr << "[tow1-archive] open result file=" << psprecomp::hex32(ctx.gpr[2])
                  << " path=\"" << path << "\"\n";
        if (ctx.gpr[2] != 0u && rt.memory().contains(ctx.gpr[2], 0x20u)) {
            const std::uint32_t file = ctx.gpr[2];
            const std::uint32_t vtable = rt.memory().load32(file);
            std::cerr << "[tow1-archive]   file=" << psprecomp::hex32(file)
                      << " vtable=" << psprecomp::hex32(vtable);
            if (rt.memory().contains(vtable, 16u)) {
                std::cerr << " vt:";
                for (std::uint32_t index = 0u; index < 4u; ++index)
                    std::cerr << " " << psprecomp::hex32(
                        rt.memory().load32(vtable + index * 4u));
            }
            std::cerr << "\n";
        }
        return;
    }
    if (target_pc != kGameHeapAlloc) return;
    if (g_heap_diag_calls <= 64u || g_heap_diag_last_size == 196u) {
        std::cerr << "[tow1-heap] result call=" << g_heap_diag_calls
                  << " uid=" << g_scheduler.current_uid()
                  << " name=\"" << g_scheduler.current_thread_name()
                  << "\" heap=" << psprecomp::hex32(g_heap_diag_last_heap)
                  << " request=" << g_heap_diag_last_size
                  << " result=" << psprecomp::hex32(ctx.gpr[2]) << "\n";
        if (ctx.gpr[2] == 0u) {
            dump_heap(rt, "failed", g_heap_diag_last_heap, g_heap_diag_last_size);
        }
    }
}

} // namespace

void report_threads() {
    if (g_intro_movie.has_mpeg_player())
        std::cerr << "[tow1] mpeg decoded_frames=" << g_intro_movie.decoded_frames()
                  << " avc_calls=" << g_intro_movie.avc_decode_calls() << "\n";
    g_scheduler.report_state(std::cerr);
    g_kernel_objects.report_state(std::cerr);
    g_io.report_state(std::cerr);
}

void register_hle(psprecomp::Runtime &runtime, std::uint32_t user_arena_start) {
    g_io.initialize(user_arena_start);

    // Scheduler <-> kernel-object seams: the scheduler owns thread state and
    // asks kernel objects for the partition arena floor and SleepSema signal;
    // kernel objects block/enqueue threads through scheduler callbacks.
    features::scheduler::SchedulerFeature::Callbacks scheduler_callbacks;
    scheduler_callbacks.partition_next_address = [] {
        return g_kernel_objects.next_partition_address();
    };
    scheduler_callbacks.movie_video_eof = [] { return g_intro_movie.video_eof(); };
    scheduler_callbacks.movie_player_present = [] {
        return g_intro_movie.has_mpeg_player();
    };
    scheduler_callbacks.signal_sleep_semaphore_for_vblank = [] {
        g_kernel_objects.signal_sleep_semaphore_for_vblank();
    };
    g_scheduler.set_callbacks(scheduler_callbacks);

    features::kernel_objects::KernelObjectsFeature::Callbacks kernel_callbacks;
    kernel_callbacks.current_uid = [] { return g_scheduler.current_uid(); };
    kernel_callbacks.current_thread_exists = [] {
        return g_scheduler.current_thread_exists();
    };
    kernel_callbacks.enqueue_thread = [](std::int32_t uid,
                                         const psprecomp::AllegrexContext &context) {
        g_scheduler.enqueue_thread(uid, context);
    };
    kernel_callbacks.suspend_current_thread = [](
        psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
        const psprecomp::AllegrexContext &suspended, const char *reason,
        const char *deadlock_message) {
        g_scheduler.suspend_current_thread(rt, ctx, suspended, reason,
                                           deadlock_message);
    };
    kernel_callbacks.next_stack_top = [] {
        return g_scheduler.next_stack_top();
    };
    kernel_callbacks.on_partition_alloc = [](psprecomp::Runtime &rt,
                                             std::uint32_t size) {
        if (heap_diag()) dump_heap(rt, "partition-alloc", kGameHeap, size);
    };
    g_kernel_objects.set_callbacks(kernel_callbacks);
    g_kernel_objects.initialize(user_arena_start);
    ge_reset();
    g_scheduler.initialize(runtime);
    if (heap_diag()) {
        psprecomp::set_runtime_pre_chained_call_hook(heap_pre_chained);
        psprecomp::set_runtime_post_chained_call_hook(heap_post_chained);
    }

    if (env_present("PSPRECOMP_TOW1_NULLQ_DIAG")) {
        psprecomp::set_runtime_pre_chained_call_hook(
            [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
               std::uint32_t target_pc, std::uint32_t depth) {
                if (target_pc != 0x08B17F8Cu || ctx.gpr[4] != 0u) return;
                const std::uint32_t recovered = rt.memory().load32(0x08D42224u);
                std::cerr << "[tow1-nullq] uid=" << g_scheduler.current_uid()
                          << " depth=" << depth
                          << " pc=" << psprecomp::hex32(ctx.pc)
                          << " ra=" << psprecomp::hex32(ctx.gpr[31])
                          << " global=" << psprecomp::hex32(recovered)
                          << " title=" << psprecomp::hex32(rt.memory().load32(0x08DB61D0u))
                          << "\n";
                if (recovered != 0u) ctx.gpr[4] = recovered;
            });
    }
    g_title_screen.register_hle(runtime);
    if (env_present("PSPRECOMP_TOW1_BRANCH_DIAG")) {
        // Diagnostic for the title's init gate: FUN_08b1f12c returns
        // (*(0x08E0E3C8) >= 2).  Log the value the guest actually observes.
        psprecomp::set_runtime_post_chained_call_hook(
            [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
               std::uint32_t target_pc, std::uint32_t depth) {
                if (target_pc != 0x08B1F12Cu) return;
                static std::uint32_t logged = 0u;
                if (logged >= 24u) return;
                ++logged;
                const std::uint32_t state = rt.memory().load32(0x08E0E3C8u);
                std::cerr << "[tow1-branch] depth=" << depth
                          << " pc=" << psprecomp::hex32(ctx.pc)
                          << " state=" << psprecomp::hex32(state)
                          << " ret=" << ctx.gpr[2] << "\n";
            });
    }

    // Scheduler + kernel object feature HLE registrations.
    g_scheduler.register_hle(runtime);
    g_kernel_objects.register_hle(runtime);

    // IoFileMgr + raw UMD disc device + ModuleMgr and sceLibFont features.
    features::io_file::IoFileMgrFeature::Callbacks io_callbacks;
    io_callbacks.note_pmf_source = [](const std::string &host_path) {
        g_intro_movie.note_pmf_source(host_path);
    };
    io_callbacks.current_uid = [] { return g_scheduler.current_uid(); };
    io_callbacks.current_thread_name = [] {
        return g_scheduler.current_thread_name();
    };
    g_io.register_hle(runtime, io_callbacks);
    g_font.register_hle(runtime);

    // Audio feature modules: shared host output start/pacing (AudioHost),
    // sceAudio hardware channels, sceSasCore VAG/ADSR synth and sceAtrac3plus
    // in-game streams. sceAudio reports guest buffers back to SAS so a SAS
    // buffer forwarded through sceAudio is not submitted twice.
    features::audio_sce::SceAudioFeature::Callbacks sce_audio_callbacks;
    sce_audio_callbacks.host = &g_audio_host;
    sce_audio_callbacks.delay_current_thread =
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
           std::uint32_t microseconds) {
            g_scheduler.delay_current_thread(rt, ctx, microseconds);
        };
    sce_audio_callbacks.note_output_buffer = [](std::uint32_t buffer) {
        g_sas_audio.observe_sce_audio_buffer(buffer);
    };
    sce_audio_callbacks.sas_last_output = [] {
        return g_sas_audio.last_output();
    };
    g_sce_audio.register_hle(runtime, sce_audio_callbacks);

    features::audio_sas::SasAudioFeature::Callbacks sas_callbacks;
    sas_callbacks.host = &g_audio_host;
    sas_callbacks.delay_current_thread =
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
           std::uint32_t microseconds) {
            g_scheduler.delay_current_thread(rt, ctx, microseconds);
        };
    g_sas_audio.register_hle(runtime, sas_callbacks);

    g_atrac3plus.register_hle(runtime);

    runtime.register_hle("sceWlanDrv", 0x0C622081u, // sceWlanGetEtherAddr
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t address = ctx.gpr[4];
            if (address != 0u && rt.memory().contains(address, 6u)) {
                const std::uint8_t mac[6] = {0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u};
                rt.memory().copy_in(address, mac);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceWlanDrv", 0xD7763699u, // sceWlanGetSwitchState
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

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
            // Live window buttons, PAD_SCRIPT events, post-OSK holds and the
            // unattended PRESS_START/MENU_BUTTON title sequence are combined
            // by the pad input feature. The returned SceCtrlData timestamp is
            // the guest scheduler clock, and LX/LY/RX/RY stay neutral 128.
            const std::uint32_t buttons = g_pad_input.injected_pad_mask(
                g_scheduler.now_us(), window_post_osk_present_count());
            for (std::uint32_t index = 0; index < count; ++index) {
                const std::uint32_t at = buffer + index * 16u;
                rt.memory().zero(at, 16u);
                rt.memory().store32(at, static_cast<std::uint32_t>(g_scheduler.now_us()));
                rt.memory().store32(at + 4u, buttons);
                // LX/LY/RX/RY stay at the neutral 128.
                rt.memory().store32(at + 8u, 0x80808080u);
                rt.memory().store32(at + 12u, 0u);
            }
            ctx.set_gpr(2, count);
        });

    runtime.register_hle("StdioForUser", 0x172D316Eu, // sceKernelStdout
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("StdioForUser", 0xA6BAB2E9u, // sceKernelStderr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 2u);
        });
    runtime.register_hle("StdioForUser", 0xF78BA90Au, // sceKernelStderr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 2u);
        });
    runtime.register_hle("StdioForUser", 0xBDBE0D60u, // sceKernelStdin
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    // Movie feature: sceDmacMemcpy + all sceMpeg imports. The callbacks give
    // the movie its guest clock and live/scripted pad state for host skipping.
    features::intro_movie::IntroMovieFeature::Callbacks movie_callbacks;
    movie_callbacks.now_us = [] { return g_scheduler.now_us(); };
    movie_callbacks.pad_buttons = [] {
        return g_pad_input.live_or_scripted_pad_mask(g_scheduler.now_us());
    };
    g_intro_movie.register_hle(runtime, movie_callbacks);

    // GE/display HLE feature: sceGe_user list operations forward to tow1_ge.cpp
    // and sceDisplay framebuffer/vblank operations forward to the presenter.
    features::ge_hle::GeHleFeature::Callbacks ge_callbacks;
    ge_callbacks.now_us = [] { return g_scheduler.now_us(); };
    ge_callbacks.set_now_us = [](std::uint64_t value) {
        g_scheduler.set_now_us(value);
    };
    ge_callbacks.delay_current_thread =
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
           std::uint32_t microseconds) {
            g_scheduler.delay_current_thread(rt, ctx, microseconds);
        };
    ge_callbacks.wake_thread_by_name = [](const char *name) {
        return g_scheduler.wake_thread_by_name(name);
    };
    ge_callbacks.reschedule_next_vblank = [] {
        g_scheduler.reschedule_next_vblank();
    };
    ge_callbacks.signal_sleep_semaphore_for_vblank = [] {
        g_kernel_objects.signal_sleep_semaphore_for_vblank();
    };
    ge_callbacks.movie_video_eof = [] { return g_intro_movie.video_eof(); };
    ge_callbacks.movie_avc_decode_calls = [] {
        return g_intro_movie.avc_decode_calls();
    };
    ge_callbacks.current_uid = [] { return g_scheduler.current_uid(); };
    ge_callbacks.current_thread_name = [] {
        return g_scheduler.current_thread_name();
    };
    g_ge_hle.register_hle(runtime, ge_callbacks);

    runtime.register_hle("scePower", 0x04B7766Eu, // scePowerRegisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xDFA8BAF8u, // scePowerUnregisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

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
    runtime.register_hle("LoadExecForUser", 0x4AC57943u, // sceKernelRegisterExitCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("LoadExecForUser", 0x05572A5Fu, // sceKernelExitGame
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (env_present("PSPRECOMP_TOW1_EXIT_DIAG")) {
                std::cerr << "[tow1-exit] ExitGame uid=" << g_scheduler.current_uid()
                          << " pc=" << psprecomp::hex32(ctx.pc)
                          << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
            }
            rt.stop("sceKernelExitGame");
        });

    runtime.register_hle("sceImpose", 0x36AA6E91u, // sceImposeSetLanguageMode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("sceUtility", 0x2A2B3DE0u, // sceUtilityLoadModule
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUtility", 0xE49BFE92u, // sceUtilityUnloadModule
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    // Character creation + OSK: system parameter queries and the
    // non-interactive on-screen keyboard dialog. The post-OSK handoff callbacks
    // feed the window presenter, pad auto input and GE diagnostics.
    features::character_creation::CharacterCreationFeature::Callbacks creation_callbacks;
    creation_callbacks.now_us = [] { return g_scheduler.now_us(); };
    creation_callbacks.mark_post_osk = [] { window_mark_post_osk(); };
    creation_callbacks.on_osk_shutdown = [](std::uint64_t now_us) {
        g_pad_input.on_osk_shutdown(now_us);
    };
    creation_callbacks.arm_post_osk_capture = [](const char *path) {
        window_arm_post_osk_capture(path);
    };
    creation_callbacks.set_ge_post_osk = [](bool active) {
        ge_set_post_osk(active);
    };
    g_character_creation.register_hle(runtime, creation_callbacks);

    // Message dialogs are non-interactive here (there is no host modal).  They
    // complete immediately so callers can advance to their normal branch.
    runtime.register_hle("sceUtility", 0x2AD8E239u, // sceUtilityMsgDialogInitStart
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            g_msgdialog_status = 4; // PSP_UTILITY_DIALOG_FINISHED
            const std::uint32_t params = ctx.gpr[4];
            if (params != 0u && rt.memory().contains(params, 0x20u)) {
                rt.memory().store32(params + 0x1Cu, 0u); // base.result
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x95FC253Bu, // sceUtilityMsgDialogUpdate
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_msgdialog_status = 4;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x9A1C91D7u, // sceUtilityMsgDialogGetStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_msgdialog_status));
        });
    runtime.register_hle("sceUtility", 0x67AF3428u, // sceUtilityMsgDialogShutdownStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_msgdialog_status = 0;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x4928BD96u, // sceUtilityMsgDialogAbort
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_msgdialog_status = 0;
            ctx.set_gpr(2, 0u);
        });

    // Savedata dialog: complete immediately. The game still polls the dialog
    // state machine, so keep a tiny status record rather than returning a
    // missing-import stop.
    runtime.register_hle("sceUtility", 0x50C4CD57u, // sceUtilitySavedataInitStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // This port has no interactive save dialog.  The title's loader
            // treats SHUTDOWN (3) as the completed-dialog state and then
            // proceeds to module loading; NONE (0) makes it bail out early.
            g_savedata_status = 3;
            if (env_present("PSPRECOMP_TOW1_SAVEDATA_DIAG")) {
                std::cerr << "[tow1-save] init param=" << psprecomp::hex32(ctx.gpr[4])
                          << " -> status=3\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x8874DBE0u, // sceUtilitySavedataGetStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (env_present("PSPRECOMP_TOW1_SAVEDATA_DIAG")) {
                std::cerr << "[tow1-save] get -> " << g_savedata_status << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_savedata_status));
        });
    runtime.register_hle("sceUtility", 0xD4B95FFBu, // sceUtilitySavedataUpdate
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // One update is enough to finish the non-interactive dialog.
            if (env_present("PSPRECOMP_TOW1_SAVEDATA_DIAG")) {
                std::cerr << "[tow1-save] update " << ctx.gpr[4]
                          << " -> status=0\n";
            }
            g_savedata_status = 0;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x9790B33Cu, // sceUtilitySavedataShutdownStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_savedata_status = 0;
            ctx.set_gpr(2, 0u);
        });

    std::cout << "tow-1 HLE: scheduler and kernel objects initialized\n";
}

} // namespace tow1

