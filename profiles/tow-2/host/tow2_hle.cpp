#include "tow2_hle.h"
#include "tow2_env.hpp"
#include "features/tow2_pad_input.hpp"
#include "features/tow2_intro_movie.hpp"
#include "features/tow2_title_screen.hpp"
#include "features/tow2_character_creation.hpp"
#include "features/tow2_field.hpp"
#include "features/tow2_audio.hpp"
#include "features/tow2_diagnostics.hpp"
#include "features/tow2_skit.hpp"
#include "tow2_isolated_aot.hpp"
#include "kernel/tow2_kernel_objects.hpp"
#include "kernel/tow2_memory_partitions.hpp"
#include "kernel/tow2_scheduler.hpp"

#include "tow2_ezbind.hpp"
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

// Secondary plain-ELF module: libfile.prx is loaded and executed at a free
// kernel-area base instead of being HLE-stubbed.
// libfile.prx is a plain ELF module loaded at 0x08000000 (its 64 KiB stack
// grows down from 0x08040000). It is executed natively; the HLE wrapper at
// NID 0xD8E69C7D calls its export at base+0x10 with gp set to g_libfile_gp.
constexpr std::uint32_t kLibfileBase = 0x08000000u;
constexpr std::uint32_t kLibfileStackTop = 0x08040000u;
constexpr std::uint32_t kLibfileStackSize = 0x00020000u;
std::uint32_t g_libfile_gp = 0;         // guest gp for libfile.prx
std::uint32_t g_libfile_stack_top = 0;  // current stack top for its calls
bool g_libfile_loaded = false;          // module_start/relocation done

// Kernel subsystems: partition arena, thread scheduler and kernel objects.
// The scheduler uses the partition bump pointer as its stack floor; kernel
// objects block and wake threads through the scheduler.
MemoryPartitions g_partitions;
Scheduler g_scheduler(g_partitions);
KernelObjects g_kernel(g_scheduler);

// Open guest file descriptor backed by a host ifstream.
//   device - true for the raw UMD block device "disc0:" (reads count 2048-byte
//            sectors and are served from the ISO image, see umd_image_path)
//   async_result - completion value returned by sceIoWaitAsyncCB/poll
struct FileHandle {
    std::ifstream stream;
    std::uint64_t size{};      // file size in bytes (from host filesystem)
    std::uint64_t position{};  // current read/write offset
    std::string psp_path;      // PSP path used to open (diagnostics/ezbind)
    std::int64_t async_result{0};
    bool writable{};           // O_WRONLY/O_RDWR open
    bool device{};             // raw disc0: sector device
};

std::unordered_map<std::int32_t, FileHandle> g_files;
std::int32_t g_next_fd = 3;
std::uint64_t g_read_diag_count = 0;
std::uint64_t g_lseek_diag_count = 0;

// EZBIND archives opened by the guest, parsed natively so the host can resolve
// entries without re-running the guest container parser.
std::unordered_map<std::string, tow2::EzbindArchive> g_ezbind_archives;

// Open directory handle for sceIoDopen/Dread/Dclose.
struct DirHandle {
    std::vector<std::filesystem::directory_entry> entries;
    std::size_t next{}; // next entry index to return
};

std::unordered_map<std::int32_t, DirHandle> g_dirs;
std::int32_t g_next_dir_fd = 0x100;

// A guest PRX/module registered through ModuleMgrForUser. Only the path is
// tracked; the main EBOOT and libfile.prx are the modules executed natively.
struct LoadedModule {
    std::string path;
};

std::unordered_map<std::int32_t, LoadedModule> g_loaded_modules;
std::int32_t g_next_module_uid = 0x700;

std::uint32_t g_module_end = psprecomp::kDefaultPspUserLoadBase;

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

bool thread_diag() {
    static const bool enabled = tow2::env_present("PSPRECOMP_THREAD_DIAG");
    return enabled;
}

bool partition_diag() {
    static const bool enabled = tow2::env_present("PSPRECOMP_PARTITION_DIAG");
    return enabled;
}

bool file_diag() {
    static const bool enabled = tow2::env_present("PSPRECOMP_FILE_DIAG");
    return enabled;
}

bool module_diag() {
    static const bool enabled = tow2::env_present("PSPRECOMP_MODULE_DIAG");
    return enabled;
}

std::uint64_t g_present_count = 0u;

// Host services owned by this HLE core. They have no static mutable globals of
// their own; all feature state lives inside these instances and is configured
// in register_hle()/register_overrides() before the runtime starts.
features::pad_input::PadInputFeature g_pad_input;
features::intro_movie::IntroMovieFeature g_intro_movie;
features::title_screen::TitleScreenFeature g_title_screen(g_scheduler, g_partitions);
features::character_creation::CharacterCreationFeature g_character_creation(g_scheduler);
features::field::FieldFeature g_field(g_scheduler, g_present_count,
                                      g_character_creation);
features::diagnostics::DiagnosticsFeature g_diagnostics(
    g_scheduler, g_kernel, g_pad_input, g_title_screen, g_intro_movie,
    g_present_count);
features::skit::SkitFeature g_skit(g_scheduler, g_present_count);
features::audio::AudioFeature g_audio(g_scheduler, g_present_count);
LibFontFeature g_libfont(g_scheduler);

constexpr std::uint32_t kIsolatedReturnSentinel = 0xDEADBEEFu;
void inspect_ezbind_archive(const std::filesystem::path &host_path,
                            const std::string &psp_path);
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
        g_scheduler.now_us() >= 10000000u) {
        std::uint32_t flag = 0u;
        if (runtime.memory().contains(0x09FA3DF0u, 4u))
            flag = runtime.memory().load32(0x09FA3DF0u);
        std::cerr << "[tow2-ge-cb] t_us=" << g_scheduler.now_us()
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

void starvation_preempt(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    // Approximate execution-driven time and model the vblank/timer signal the
    // title's SleepSema wait depends on.
    static const bool vblank_sema =
        !tow2::env_present("PSPRECOMP_TOW2_NO_VBLANK_SEMA");
    if (vblank_sema) {
        g_scheduler.advance_time(5000u);
        g_kernel.handle_vblank_tick(g_scheduler, g_title_screen.mount_thread_uid());
    }
    g_scheduler.preempt_current(runtime, ctx);
}

void delete_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == g_scheduler.current_uid()) {
        // sceKernelDeleteThread is specified for other (dormant) threads, but
        // some titles use it as an exit path. Preserve that behavior.
        g_scheduler.complete_current_thread(runtime, ctx);
        return;
    }
    const Scheduler::ThreadRecord *target = g_scheduler.find_thread(uid);
    if (target == nullptr) {
        ctx.set_gpr(2, 0x80020198u); // UNKNOWN_THID
        return;
    }

    // Copy the fields used by diagnostics/features before running callbacks:
    // the title handoff spawns threads and can rehash the thread table.
    const std::string name = target->name;
    const std::uint32_t pc = target->context.pc;
    g_intro_movie.note_thread_deleted(runtime, ctx, name);
    if (thread_diag()) {
        std::cerr << "[tow2] delete thread uid=" << uid << " name=\"" << name
                  << "\" pc=" << psprecomp::hex32(pc) << "\n";
    }
    // Title-screen handoff: the module checks PSPRECOMP_TOW2_TITLE_TRIGGER
    // itself and does nothing for ordinary thread deletions.
    if (name == "soundThread" &&
        g_title_screen.on_sound_thread_deleted(runtime, ctx)) {
        g_diagnostics.on_title_mount_started();
    }

    g_scheduler.remove_thread(runtime, uid);
    ctx.set_gpr(2, 0u);
}

// ---------------------------------------------------------------------------
// IoFileMgrForUser
// ---------------------------------------------------------------------------

bool is_device_root(const std::string &psp_path) {
    const auto colon = psp_path.find(':');
    if (colon == std::string::npos) return false;
    std::string rest = psp_path.substr(colon + 1u);
    while (!rest.empty() && (rest.front() == '/' || rest.front() == '\\')) {
        rest.erase(rest.begin());
    }
    return rest.empty();
}

const tow2::EzbindArchive *find_ezbind_archive(const std::string &psp_path) {
    const auto it = g_ezbind_archives.find(psp_path);
    return it == g_ezbind_archives.end() ? nullptr : &it->second;
}

void inspect_ezbind_archive(const std::filesystem::path &host_path,
                            const std::string &psp_path) {
    if (host_path.extension() != ".arc") return;
    if (g_ezbind_archives.contains(psp_path)) return;

    tow2::EzbindArchive archive;
    std::string error;
    if (!archive.load(host_path, &error)) {
        if (file_diag()) {
            std::cerr << "[tow2][ezbind] skip \"" << psp_path << "\": " << error
                      << "\n";
        }
        return;
    }

    std::cerr << "[tow2][ezbind] archive=\"" << psp_path << "\" version="
              << archive.version() << " entries=" << archive.entries().size()
              << "\n";
    for (const auto &entry : archive.entries()) {
        std::cerr << "[tow2][ezbind]   " << entry.name << " off="
                  << entry.data_offset << " size=" << entry.size << " hash="
                  << psprecomp::hex32(entry.hash) << "\n";
    }
    g_ezbind_archives.emplace(psp_path, std::move(archive));
}

std::filesystem::path umd_image_path(psprecomp::Runtime &runtime) {    if (const char *configured = tow2::env_value("PSPRECOMP_TOW2_ISO");
        configured != nullptr && *configured != '\0') {
        return std::filesystem::path(configured);
    }
    return runtime.game_root().parent_path() / "tow2.iso";
}

std::int32_t open_host_file(psprecomp::Runtime &runtime, const std::string &psp_path,
                            std::uint32_t flags) {
    if (is_device_root(psp_path)) {
        const std::filesystem::path image = umd_image_path(runtime);
        std::error_code device_error;
        if (!std::filesystem::is_regular_file(image, device_error)) {
            if (file_diag()) {
                std::cerr << "[tow2][io] device ENOENT \"" << psp_path << "\" -> "
                          << image.string() << "\n";
            }
            return 0x80010002;
        }
        FileHandle handle{};
        handle.stream.open(image, std::ios::binary);
        if (!handle.stream) return 0x80010001;
        handle.size = std::filesystem::file_size(image, device_error);
        handle.position = 0;
        handle.psp_path = psp_path;
        handle.device = true;
        const std::int32_t fd = g_next_fd++;
        g_files.emplace(fd, std::move(handle));
        if (file_diag()) {
            std::cerr << "[tow2][io] open device fd=" << fd
                      << " image=\"" << image.string() << "\" size="
                      << g_files[fd].size << "\n";
        }
        return fd;
    }

    const std::filesystem::path host_path = runtime.translate_path(psp_path);
    std::error_code error;
    if (!std::filesystem::is_regular_file(host_path, error)) {
        if (file_diag()) {
            std::cerr << "[tow2][io] open ENOENT \"" << psp_path << "\" -> "
                      << host_path.string() << "\n";
        }
        return 0x80010002; // ENOENT
    }
    FileHandle handle{};
    handle.stream.open(host_path, std::ios::binary);
    if (!handle.stream) return 0x80010001; // EACCES
    handle.size = std::filesystem::file_size(host_path, error);
    handle.position = 0;
    handle.psp_path = psp_path;
    handle.writable = (flags & 3u) != 1u; // O_WRONLY or O_RDWR
    if (host_path.extension() == ".pmf") {
        // PSMF packets are 2048 bytes; the packet count drives ringbuffer
        // accounting for the intro movie (features/tow2_intro_movie.cpp).
        g_intro_movie.note_pmf_source(
            host_path.string(), static_cast<std::uint32_t>(handle.size / 2048u));
    }

    const std::int32_t fd = g_next_fd++;
    g_files.emplace(fd, std::move(handle));
    if (file_diag()) {
        std::cerr << "[tow2][io] open fd=" << fd << " size=" << g_files[fd].size
                  << " \"" << psp_path << "\"\n";
    }
    inspect_ezbind_archive(host_path, psp_path);
    return fd;
}

void io_open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    const std::int32_t fd = open_host_file(runtime, path, ctx.gpr[5]);
    ctx.set_gpr(2, static_cast<std::uint32_t>(fd));
    if (file_diag() && fd >= 0) {
        std::cerr << "[tow2][io] open-ra fd=" << fd
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " uid=" << g_scheduler.current_uid()
                  << " path=\"" << path << "\"\n";
    }
}

void io_open_async(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    io_open(runtime, ctx);
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[2]);
    if (fd >= 0) {
        const auto handle = g_files.find(fd);
        if (handle != g_files.end()) handle->second.async_result = 0;
    }
}

void io_close(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, g_files.erase(fd) == 1u ? 0u : 0x80010009u);
}

std::int32_t read_host_file(psprecomp::Runtime &runtime, std::int32_t fd,
                            std::uint32_t buffer, std::uint32_t size,
                            std::uint32_t caller_ra = 0u) {
    const auto handle = g_files.find(fd);
    if (handle == g_files.end()) return 0x80010009; // EBADF
    if (size == 0u) return 0;

    // The raw UMD device is addressed in 2048-byte sectors by this engine:
    // sceIoRead's count is a sector count, and the return value is the number
    // of sectors read. Normal files use byte counts.
    constexpr std::uint64_t kSectorSize = 2048u;
    const bool device = handle->second.device;
    const std::uint64_t requested =
        device ? static_cast<std::uint64_t>(size) * kSectorSize
               : static_cast<std::uint64_t>(size);
    if (requested > std::numeric_limits<std::uint32_t>::max() ||
        buffer == 0u ||
        !runtime.memory().contains(buffer, static_cast<std::size_t>(requested)))
        return 0x80010014;

    const std::uint64_t remaining =
        handle->second.size > handle->second.position
            ? handle->second.size - handle->second.position : 0u;
    const std::size_t to_read =
        static_cast<std::size_t>(std::min<std::uint64_t>(requested, remaining));
    if (to_read == 0u) return 0;

    std::vector<std::uint8_t> data(to_read);
    handle->second.stream.clear();
    handle->second.stream.seekg(static_cast<std::streamoff>(handle->second.position));
    handle->second.stream.read(reinterpret_cast<char *>(data.data()),
                               static_cast<std::streamsize>(to_read));
    const std::size_t got = static_cast<std::size_t>(handle->second.stream.gcount());
    if (got != 0u) {
        runtime.memory().copy_in(buffer, std::span<const std::uint8_t>(data.data(), got));
        handle->second.position += got;
    }
    if (device && got >= 1369296u &&
        runtime.memory().contains(buffer, 8u)) {
        const std::uint64_t start = handle->second.position - got;
        char head[9] = {};
        for (std::uint32_t i = 0; i < 8u; ++i) {
            head[i] = static_cast<char>(runtime.memory().load8(buffer + i));
        }
        std::cerr << "[tow2][archive] raw device load start=" << start
                  << " bytes=" << got << " buf="
                  << psprecomp::hex32(buffer) << " head=\"" << head
                  << "\" path=\"" << handle->second.psp_path
                  << "\" t_us=" << g_scheduler.now_us()
                  << " ra=" << psprecomp::hex32(caller_ra)
                  << " uid=" << g_scheduler.current_uid() << "\n";
        g_character_creation.note_archive_read(got);
        g_title_screen.note_title_archive_loaded(
            buffer, static_cast<std::uint32_t>(got));
        if (runtime.memory().contains(buffer + 0x160u, 16u) &&
            runtime.memory().contains(buffer + 0x26Cu, 4u)) {
            char name[16] = {};
            for (std::uint32_t i = 0; i < 15u; ++i) {
                name[i] = static_cast<char>(runtime.memory().load8(buffer + 0x160u + i));
            }
            std::cerr << "[tow2][archive] name_table[0]=\"" << name
                      << "\" entry_data_head="
                      << psprecomp::hex32(runtime.memory().load32(buffer + 0x26Cu))
                      << "\n";
        }
    }
    if (file_diag() && g_read_diag_count < 24u) {        ++g_read_diag_count;
        const Scheduler::ThreadRecord *current =
            g_scheduler.find_thread(g_scheduler.current_uid());
        std::cerr << "[tow2][io] read fd=" << fd << " request=" << size
                  << (device ? " sectors" : " bytes")
                  << " bytes=" << got << " pos=" << handle->second.position
                  << " buf=" << psprecomp::hex32(buffer)
                  << " ra=" << psprecomp::hex32(caller_ra)
                  << " uid=" << g_scheduler.current_uid()
                  << " name=\"" << (current != nullptr ? current->name : "?")
                  << "\" path=\"" << handle->second.psp_path << "\"\n";
    }
    if (device)
        return static_cast<std::int32_t>(got / kSectorSize);
    return static_cast<std::int32_t>(got);
}

void io_read(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, static_cast<std::uint32_t>(read_host_file(
        runtime, static_cast<std::int32_t>(ctx.gpr[4]), ctx.gpr[5], ctx.gpr[6],
        ctx.gpr[31])));
}

void io_read_async(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t result = read_host_file(runtime, fd, ctx.gpr[5], ctx.gpr[6],
                                               ctx.gpr[31]);
    const auto handle = g_files.find(fd);
    if (handle != g_files.end()) handle->second.async_result = result;
    ctx.set_gpr(2, 0u);
}

void io_wait_async_cb(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t result_pointer = ctx.gpr[5];
    const auto handle = g_files.find(fd);
    const std::int64_t result = handle != g_files.end() ? handle->second.async_result : 0;
    if (result_pointer != 0u && runtime.memory().contains(result_pointer, 8u)) {
        runtime.memory().store32(result_pointer,
                                 static_cast<std::uint32_t>(result));
        runtime.memory().store32(result_pointer + 4u,
                                 static_cast<std::uint32_t>(
                                     static_cast<std::uint64_t>(result) >> 32u));
    }
    ctx.set_gpr(2, 0u);
}

void io_lseek(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    // MIPS o32 aligns a 64-bit argument to an even register pair: the fd is
    // a0, the aligned SceOff occupies a2/a3, and whence is a4 (t0).
    const std::int64_t offset = static_cast<std::int64_t>(
        static_cast<std::uint64_t>(ctx.gpr[6]) |
        (static_cast<std::uint64_t>(ctx.gpr[7]) << 32u));
    const std::int32_t whence = static_cast<std::int32_t>(ctx.gpr[8]);
    const auto handle = g_files.find(fd);
    if (handle == g_files.end()) {
        ctx.set_gpr(2, 0x80010009u);
        ctx.set_gpr(3, 0u);
        return;
    }
    const std::int64_t byte_offset = handle->second.device ? offset * 2048 : offset;
    std::int64_t position = 0;
    if (whence == 0) position = byte_offset;
    else if (whence == 1) position = static_cast<std::int64_t>(handle->second.position) + byte_offset;
    else position = static_cast<std::int64_t>(handle->second.size) + byte_offset;
    if (position < 0) position = 0;
    if (static_cast<std::uint64_t>(position) > handle->second.size) {
        position = static_cast<std::int64_t>(handle->second.size);
    }
    handle->second.position = static_cast<std::uint64_t>(position);
    handle->second.stream.clear();
    handle->second.stream.seekg(static_cast<std::streamoff>(position));
    if (file_diag() && g_lseek_diag_count < 24u) {
        ++g_lseek_diag_count;
        std::cerr << "[tow2][io] lseek fd=" << fd << " offset=" << offset
                  << " whence=" << whence << " -> " << position
                  << " path=\"" << handle->second.psp_path << "\"\n";
    }
    const std::int64_t logical_position =
        handle->second.device ? position / 2048 : position;
    ctx.set_gpr(2, static_cast<std::uint32_t>(static_cast<std::uint64_t>(logical_position)));
    ctx.set_gpr(3, static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(logical_position) >> 32u));
}

void io_getstat(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    const std::uint32_t stat_pointer = ctx.gpr[5];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    if (is_device_root(path)) {
        const std::filesystem::path image = umd_image_path(runtime);
        std::error_code device_error;
        const std::uint64_t size = std::filesystem::is_regular_file(image, device_error)
            ? std::filesystem::file_size(image, device_error) : 0u;
        if (stat_pointer == 0u || !runtime.memory().contains(stat_pointer, 88u)) {
            ctx.set_gpr(2, 0x80010014u);
            return;
        }
        runtime.memory().zero(stat_pointer, 88u);
        runtime.memory().store32(stat_pointer, 0x21FFu);
        runtime.memory().store32(stat_pointer + 8u,
                                 static_cast<std::uint32_t>(size));
        runtime.memory().store32(stat_pointer + 12u,
                                 static_cast<std::uint32_t>(size >> 32u));
        ctx.set_gpr(2, 0u);
        return;
    }

    const std::filesystem::path host_path = runtime.translate_path(path);
    std::error_code error;
    const bool directory = std::filesystem::is_directory(host_path, error);
    const bool regular = std::filesystem::is_regular_file(host_path, error);
    if (!directory && !regular) {
        ctx.set_gpr(2, 0x80010002u);
        return;
    }
    if (stat_pointer == 0u || !runtime.memory().contains(stat_pointer, 88u)) {
        ctx.set_gpr(2, 0x80010014u);
        return;
    }
    const std::uint64_t size = regular
        ? std::filesystem::file_size(host_path, error) : 0u;
    runtime.memory().zero(stat_pointer, 88u);
    runtime.memory().store32(stat_pointer, directory ? 0x11FFu : 0x21FFu);
    runtime.memory().store32(stat_pointer + 8u, static_cast<std::uint32_t>(size));
    runtime.memory().store32(stat_pointer + 12u,
                             static_cast<std::uint32_t>(size >> 32u));
    ctx.set_gpr(2, 0u);
}

void io_dopen(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    const std::filesystem::path host_path = runtime.translate_path(path);
    std::error_code error;
    if (!std::filesystem::is_directory(host_path, error)) {
        ctx.set_gpr(2, 0x80010002u);
        return;
    }
    DirHandle handle{};
    for (const auto &entry : std::filesystem::directory_iterator(host_path, error)) {
        handle.entries.push_back(entry);
    }
    const std::int32_t uid = g_next_dir_fd++;
    g_dirs.emplace(uid, std::move(handle));
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void io_dread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t entry_pointer = ctx.gpr[5];
    const auto handle = g_dirs.find(uid);
    if (handle == g_dirs.end() || handle->second.next >= handle->second.entries.size()) {
        ctx.set_gpr(2, 0u);
        return;
    }
    if (entry_pointer == 0u || !runtime.memory().contains(entry_pointer, 352u)) {
        ctx.set_gpr(2, 0x80010014u);
        return;
    }
    const std::filesystem::directory_entry &entry =
        handle->second.entries[handle->second.next++];
    std::error_code error;
    const bool directory = entry.is_directory(error);
    const std::uint64_t size = entry.is_regular_file(error)
        ? entry.file_size(error) : 0u;
    runtime.memory().zero(entry_pointer, 352u);
    runtime.memory().store32(entry_pointer, directory ? 0x11FFu : 0x21FFu);
    runtime.memory().store32(entry_pointer + 8u, static_cast<std::uint32_t>(size));
    runtime.memory().store32(entry_pointer + 12u,
                             static_cast<std::uint32_t>(size >> 32u));
    const std::string name = entry.path().filename().string();
    std::vector<std::uint8_t> bytes(name.begin(), name.end());
    bytes.push_back(0u);
    if (bytes.size() > 256u) bytes.resize(256u);
    runtime.memory().copy_in(entry_pointer + 88u, bytes);
    ctx.set_gpr(2, 1u);
}

void io_dclose(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, g_dirs.erase(uid) == 1u ? 0u : 0x80010009u);
}

void io_devctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t out_pointer = ctx.gpr[8];
    const std::uint32_t out_size = ctx.gpr[9];
    if (out_pointer != 0u && out_size != 0u &&
        runtime.memory().contains(out_pointer, out_size)) {
        runtime.memory().zero(out_pointer, out_size);
    }
    if (file_diag()) {
        std::cerr << "[tow2][io] devctl cmd=" << psprecomp::hex32(ctx.gpr[5])
                  << " out_size=" << out_size << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void io_ioctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t out_pointer = ctx.gpr[8];
    const std::uint32_t out_size = ctx.gpr[9];
    if (out_pointer != 0u && out_size != 0u &&
        runtime.memory().contains(out_pointer, out_size)) {
        runtime.memory().zero(out_pointer, out_size);
    }
    ctx.set_gpr(2, 0u);
}

void io_write(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto handle = g_files.find(fd);
    if (handle == g_files.end()) {
        ctx.set_gpr(2, 0x80010009u);
        return;
    }
    ctx.set_gpr(2, handle->second.writable ? ctx.gpr[6] : 0x80010001u);
}

void io_rename(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t old_pointer = ctx.gpr[4];
    const std::uint32_t new_pointer = ctx.gpr[5];
    std::string old_path;
    std::string new_path;
    if (old_pointer != 0u && runtime.memory().contains(old_pointer, 1u))
        old_path = runtime.memory().read_c_string(old_pointer, 1024u);
    if (new_pointer != 0u && runtime.memory().contains(new_pointer, 1u))
        new_path = runtime.memory().read_c_string(new_pointer, 1024u);
    std::error_code error;
    std::filesystem::rename(runtime.translate_path(old_path),
                            runtime.translate_path(new_path), error);
    ctx.set_gpr(2, error ? 0x80010005u : 0u);
}

// ---------------------------------------------------------------------------
// ModuleMgrForUser
// ---------------------------------------------------------------------------

void load_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    const std::int32_t uid = g_next_module_uid++;
    g_loaded_modules.emplace(uid, LoadedModule{path});
    if (module_diag()) {
        std::cerr << "[tow2][module] load uid=" << uid << " path=\"" << path
                  << "\" flags=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void start_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t status_pointer = ctx.gpr[7];
    if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
        runtime.memory().store32(status_pointer, 0u);
    }
    if (module_diag()) {
        std::cerr << "[tow2][module] start uid=" << uid << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void stop_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t status_pointer = ctx.gpr[7];
    if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
        runtime.memory().store32(status_pointer, 0u);
    }
    ctx.set_gpr(2, 0u);
}

void unload_module(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, g_loaded_modules.erase(uid) == 1u ? 0u : 0x80020130u);
}

void stop_unload_self_module_with_status(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}

// Load and register the plain-ELF libfile.prx secondary module.
void load_libfile_module(psprecomp::Runtime &runtime, const std::filesystem::path &path) {
    if (g_libfile_loaded) return;
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        std::cerr << "[tow2][module] libfile.prx not found: " << path.string() << "\n";
        return;
    }
    auto elf = psprecomp::Elf32Image::from_file(path);
    const auto stats = elf.load_and_relocate(runtime.memory(), kLibfileBase);
    if (stats.unsupported != 0u || stats.invalid != 0u) {
        std::cerr << "[tow2][module] libfile relocation failed: unsupported="
                  << stats.unsupported << " invalid=" << stats.invalid << "\n";
        return;
    }
    const auto module = elf.find_module_info(runtime.memory(), kLibfileBase);
    if (!module) {
        std::cerr << "[tow2][module] libfile module info not found\n";
        return;
    }
    g_libfile_gp = module->gp;
    g_libfile_stack_top = kLibfileStackTop;
    runtime.memory().zero(kLibfileStackTop - kLibfileStackSize, kLibfileStackSize);
    psprecomp::libfile_register_generated_functions(runtime);
    g_libfile_loaded = true;
    std::cerr << "[tow2][module] libfile loaded base=" << psprecomp::hex32(kLibfileBase)
              << " gp=" << psprecomp::hex32(g_libfile_gp) << "\n";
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
                                   [] { return g_scheduler.now_us(); });
    g_character_creation.register_overrides(runtime);
    g_diagnostics.register_overrides(runtime);
}

void register_hle(psprecomp::Runtime &runtime, std::uint32_t user_arena_start) {
    g_diagnostics.set_archive_inspector(&inspect_ezbind_archive);
    g_diagnostics.register_hooks();
    // Title screen: reserved thread entries, GE draw stub and the
    // movie-ended handoff live in features/tow2_title_screen.cpp.
    g_title_screen.register_hle(runtime);
    g_partitions.reset(user_arena_start);
    g_module_end = user_arena_start;
    g_diagnostics.run_startup_probes(runtime, user_arena_start);
    load_libfile_module(runtime,
        runtime.game_root() / "PSP_GAME/USRDIR/module/libfile.prx");
    g_title_screen.set_mount_thread_uid(-1);
    g_scheduler.initialize(runtime);
    g_kernel.reset();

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
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_scheduler.now_us()));
        });
    runtime.register_hle("UtilsForUser", 0x27CC57F0u, // sceKernelLibcTime
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(g_scheduler.now_us() / 1000000u);
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 4u))
                rt.memory().store32(ctx.gpr[4], seconds);
            ctx.set_gpr(2, seconds);
        });
    runtime.register_hle("UtilsForUser", 0x71EC4271u, // sceKernelLibcGettimeofday
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(g_scheduler.now_us() / 1000000u);
            const std::uint32_t microseconds =
                static_cast<std::uint32_t>(g_scheduler.now_us() % 1000000u);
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

    runtime.register_hle("SysMemUserForUser", 0x237DBD4Fu, // sceKernelAllocPartitionMemory
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t name_pointer = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[7];
            std::string name = "partition";
            if (name_pointer != 0u && rt.memory().contains(name_pointer, 1u)) {
                name = rt.memory().read_c_string(name_pointer, 128u);
            }
            const MemoryPartitions::Allocation alloc = g_partitions.allocate(
                rt, size, g_scheduler.next_stack_top(), name);
            if (alloc.error != 0u) {
                ctx.set_gpr(2, alloc.error); // NO_MEMORY
                return;
            }
            if (thread_diag() || partition_diag()) {
                std::cerr << "[tow2] partition alloc uid=" << alloc.uid << " name=\"" << name
                          << "\" addr=" << psprecomp::hex32(alloc.address)
                          << " size=" << psprecomp::hex32(alloc.size)
                          << " next=" << psprecomp::hex32(g_partitions.next_address())
                          << " stack_top=" << psprecomp::hex32(g_scheduler.next_stack_top())
                          << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(alloc.uid));
        });
    runtime.register_hle("SysMemUserForUser", 0x9D9A5BA1u, // sceKernelGetBlockHeadAddr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            const MemoryPartitions::Block *block = g_partitions.find(uid);
            ctx.set_gpr(2, block != nullptr ? block->address : 0u);
        });
    runtime.register_hle("SysMemUserForUser", 0xB6D61D02u, // sceKernelFreePartitionMemory
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            ctx.set_gpr(2, g_partitions.free_block(uid) ? 0u : 0x800200CBu);
        });
    runtime.register_hle("SysMemUserForUser", 0xA291F107u, // sceKernelMaxFreeMemSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, g_partitions.max_free_size(g_scheduler.next_stack_top()));
        });

    // Raw block allocator: Alloc returns a UID; GetMemoryBlockAddr writes the
    // guest address to the caller's pointer. The game uses this for its heap.
    runtime.register_hle("SysMemUserForUser", 0xFE707FDFu, // sceKernelAllocMemoryBlock
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t name_pointer = ctx.gpr[4];
            const std::uint32_t size = ctx.gpr[6];
            const std::uint32_t params = ctx.gpr[7];
            if (params != 0u && rt.memory().contains(params, 4u) &&
                rt.memory().load32(params) != 4u) {
                ctx.set_gpr(2, 0x800200D3u);
                return;
            }
            std::string name = "memblock";
            if (name_pointer != 0u && rt.memory().contains(name_pointer, 1u)) {
                name = rt.memory().read_c_string(name_pointer, 128u);
            }
            const MemoryPartitions::Allocation alloc = g_partitions.allocate(
                rt, size, g_scheduler.next_stack_top(), name);
            if (alloc.error != 0u) {
                ctx.set_gpr(2, alloc.error); // NO_MEMORY
                return;
            }
            if (thread_diag() || partition_diag()) {
                std::cerr << "[tow2] memblock alloc uid=" << alloc.uid << " name=\"" << name
                          << "\" addr=" << psprecomp::hex32(alloc.address)
                          << " size=" << psprecomp::hex32(alloc.size) << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(alloc.uid));
        });
    runtime.register_hle("SysMemUserForUser", 0xDB83A952u, // sceKernelGetMemoryBlockAddr
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            const std::uint32_t out_pointer = ctx.gpr[5];
            const MemoryPartitions::Block *block = g_partitions.find(uid);
            if (block == nullptr) {
                ctx.set_gpr(2, 0x800200D3u);
                return;
            }
            if (out_pointer != 0u && rt.memory().contains(out_pointer, 4u)) {
                rt.memory().store32(out_pointer, block->address);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("SysMemUserForUser", 0x50F61D8Au, // sceKernelFreeMemoryBlock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            ctx.set_gpr(2, g_partitions.free_block(uid) ? 0u : 0x800200D3u);
        });

    runtime.register_hle("Kernel_Library", 0x092968F4u, // sceKernelCpuSuspendIntr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("Kernel_Library", 0x5F10D406u, // sceKernelCpuResumeIntr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    runtime.register_hle("ThreadManForUser", 0xE1619D7Cu, // sceKernelSysClock2USecWide
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint64_t clock =
                static_cast<std::uint64_t>(ctx.gpr[4]) |
                (static_cast<std::uint64_t>(ctx.gpr[5]) << 32u);
            const std::uint32_t usec_pointer = ctx.gpr[6];
            const std::uint32_t sec_pointer = ctx.gpr[7];
            if (usec_pointer != 0u && rt.memory().contains(usec_pointer, 4u)) {
                rt.memory().store32(usec_pointer,
                                    static_cast<std::uint32_t>(clock % 1000000u));
            }
            if (sec_pointer != 0u && rt.memory().contains(sec_pointer, 4u)) {
                rt.memory().store32(sec_pointer,
                                    static_cast<std::uint32_t>(clock / 1000000u));
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x110DEC9Au, // sceKernelUSec2SysClock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4]);
            ctx.set_gpr(3, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x369ED59Du, // sceKernelGetSystemTimeLow
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_scheduler.now_us()));
        });
    runtime.register_hle("ThreadManForUser", 0x82BC5777u, // sceKernelGetSystemTimeWide
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_scheduler.now_us()));
            ctx.set_gpr(3, static_cast<std::uint32_t>(g_scheduler.now_us() >> 32u));
        });

    runtime.register_hle("ThreadManForUser", 0x9ACE131Eu, // sceKernelSleepThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_scheduler.hle_sleep_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xD59EAD2Fu, // sceKernelWakeupThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_scheduler.hle_wakeup_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x82826F70u, // sceKernelSleepThreadCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            // Spin only the title mount thread: it is created at the movie
            // handoff, so boot is unaffected. This keeps it runnable (priority
            // 17) and prevents the scheduler from resuming user_main (63)
            // before the mount and its asset dispatch have run.
            if (g_title_screen.mount_thread_uid() >= 0 &&
                g_scheduler.current_uid() == g_title_screen.mount_thread_uid() &&
                tow2::env_present("PSPRECOMP_TOW2_MOUNT_SPIN")) {
                ctx.set_gpr(2, 0u);
                return;
            }
            if (tow2::env_present("PSPRECOMP_TOW2_SLEEP_CB_NOW")) {
                g_scheduler.hle_delay_current_thread(rt, ctx, 1000u);
                return;
            }
            // The module pump (0x08A6C3D8) signals SleepSema and then calls
            // SleepThreadCB from 0x08A70418, expecting the frame interrupt to
            // resume it. No guest WakeupThread ever targets that thread, and
            // the title has no alarm/vblank-handler imports, so the only
            // frame-paced source is the vblank tick. Model that wakeup here;
            // other SleepThreadCB users keep true indefinite-sleep semantics.
            if (ctx.gpr[31] == 0x08A70420u &&
                !tow2::env_present("PSPRECOMP_TOW2_SLEEP_CB_INFINITE")) {
                g_scheduler.hle_delay_current_thread(rt, ctx, 16683u);
                return;
            }
            g_scheduler.hle_sleep_thread(rt, ctx);
        });

    runtime.register_hle("ThreadManForUser", 0x8125221Du, // sceKernelCreateMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_create_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xE9B3061Eu, // sceKernelSendMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_send_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x18260574u, // sceKernelReceiveMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_receive_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x0D81716Au, // sceKernelPollMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_poll_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x86255ADAu, // sceKernelDeleteMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_delete_mbx(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0x55C20A00u, // sceKernelCreateEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_create_event_flag(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x1FB15A32u, // sceKernelSetEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_set_event_flag(rt, ctx, g_intro_movie.video_eof()); });
    runtime.register_hle("ThreadManForUser", 0x812346E4u, // sceKernelClearEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_clear_event_flag(rt, ctx, g_intro_movie.video_eof()); });
    runtime.register_hle("ThreadManForUser", 0x402FCF22u, // sceKernelWaitEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_wait_event_flag(rt, ctx, g_intro_movie.video_eof()); });
    runtime.register_hle("ThreadManForUser", 0x30FD48F0u, // sceKernelPollEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_poll_event_flag(rt, ctx, g_intro_movie.video_eof()); });
    runtime.register_hle("ThreadManForUser", 0xA66B0120u, // sceKernelReferEventFlagStatus
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_refer_event_flag_status(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xEF9E4C70u, // sceKernelDeleteEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_delete_event_flag(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xB7D098C6u, // sceKernelCreateMutex
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_create_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xB011B11Fu, // sceKernelLockMutex
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_lock_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x6B30100Fu, // sceKernelUnlockMutex
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_unlock_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xF8170FBEu, // sceKernelDeleteMutex
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_delete_mutex(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xD6DA4BA1u, // sceKernelCreateSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_create_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x4E3A1105u, // sceKernelWaitSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_wait_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x6D212BACu, // sceKernelWaitSemaCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_wait_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x3F53E640u, // sceKernelSignalSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_signal_semaphore(rt, ctx, g_title_screen.mount_thread_uid()); });
    runtime.register_hle("ThreadManForUser", 0x58B1F937u, // sceKernelPollSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_poll_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x28B6489Cu, // sceKernelDeleteSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_delete_semaphore(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xE81CAF8Fu, // sceKernelCreateCallback
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_create_callback(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xEDBA5844u, // sceKernelDeleteCallback
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_kernel.hle_delete_callback(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x2A3D44FFu, // sceKernelGetCallbackCount
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("ThreadManForUser", 0x349D6D6Cu, // sceKernelCheckCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    runtime.register_hle("ThreadManForUser", 0x446D8DE6u, // sceKernelCreateThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_scheduler.hle_create_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xF475845Du, // sceKernelStartThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_scheduler.hle_start_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xAA73C935u, // sceKernelExitThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (Scheduler::ThreadRecord *current =
                    g_scheduler.find_thread(g_scheduler.current_uid());
                current != nullptr) {
                current->exit_status = ctx.gpr[4];
            }
            g_scheduler.complete_current_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x809CE29Bu, // sceKernelExitDeleteThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (Scheduler::ThreadRecord *current =
                    g_scheduler.find_thread(g_scheduler.current_uid());
                current != nullptr) {
                current->exit_status = ctx.gpr[4];
            }
            g_scheduler.complete_current_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x9FA03CD3u, // sceKernelDeleteThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delete_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x293B45B8u, // sceKernelGetThreadId
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_scheduler.current_uid()));
        });
    runtime.register_hle("ThreadManForUser", 0xCEADEB47u, // sceKernelDelayThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            g_scheduler.hle_delay_current_thread(rt, ctx, ctx.gpr[4]);
        });
    runtime.register_hle("ThreadManForUser", 0x68DA9E36u, // sceKernelDelayThreadCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            g_scheduler.hle_delay_current_thread(rt, ctx, ctx.gpr[4]);
        });
    runtime.register_hle("ThreadManForUser", 0x278C0DF5u, // sceKernelWaitThreadEnd
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_scheduler.hle_wait_thread_end(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x840E8133u, // sceKernelWaitThreadEndCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { g_scheduler.hle_wait_thread_end(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x71BC9871u, // sceKernelChangeThreadPriority
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
            if (uid == 0) uid = g_scheduler.current_uid();
            Scheduler::ThreadRecord *thread = g_scheduler.find_thread(uid);
            if (thread == nullptr) {
                ctx.set_gpr(2, 0x80020198u);
                return;
            }
            thread->priority = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0xEA748E31u, // sceKernelChangeCurrentThreadAttr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t attributes = ctx.gpr[4];
            const std::uint32_t mask = ctx.gpr[5];
            Scheduler::ThreadRecord *current =
                g_scheduler.find_thread(g_scheduler.current_uid());
            if (current != nullptr) {
                current->attributes =
                    (current->attributes & ~mask) | (attributes & mask);
            }
            ctx.set_gpr(2, 0u);
        });

    // Intro movie: sceDmacMemcpy (movie-frame present) + the full sceMpeg
    // contract live in features/tow2_intro_movie.cpp.
    features::intro_movie::IntroMovieFeature::Callbacks movie_callbacks;
    movie_callbacks.present_count = [] {
        return static_cast<std::uint32_t>(g_present_count);
    };
    movie_callbacks.reset_event_flag = [](psprecomp::Runtime &api,
                                          const std::string &name,
                                          std::uint32_t pattern) {
        return g_kernel.reset_named_event_flag(api, name, pattern);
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
            g_scheduler.advance_time(16683u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x46F186C3u, // sceDisplayWaitVblankStartCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_scheduler.advance_time(16683u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x8EB9EC49u, // sceDisplayWaitVblankCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_scheduler.advance_time(16683u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x984C27E7u, // sceDisplayWaitVblank
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_scheduler.advance_time(16683u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x9C6EAAD7u, // sceDisplayGetVcount
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t vcount =
                static_cast<std::uint32_t>(g_scheduler.now_us() / 16683u);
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
            std::uint32_t buttons = g_pad_input.injected_pad_mask(g_scheduler.now_us());
            if (tow2::env_present("PSPRECOMP_TOW2_CTRL_DIAG")) {
                static std::uint64_t reads = 0u;
                ++reads;
                if (reads <= 16u || reads % 600u == 0u || buttons != 0u) {
                    static std::uint64_t logged = 0u;
                    if (logged++ < 240u) {
                        std::cerr << "[tow2-ctrl] reads=" << reads
                                  << " frame=" << g_present_count
                                  << " t_us=" << g_scheduler.now_us()
                                  << " buttons=" << psprecomp::hex32(buttons)
                                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                                  << "\n";
                    }
                }
            }
            for (std::uint32_t index = 0; index < count; ++index) {
                const std::uint32_t at = buffer + index * 16u;
                rt.memory().zero(at, 16u);
                rt.memory().store32(at, static_cast<std::uint32_t>(g_scheduler.now_us()));
                rt.memory().store32(at + 4u, buttons);
                rt.memory().store32(at + 8u, g_pad_input.injected_analog(g_scheduler.now_us()));
                rt.memory().store32(at + 12u, 0u);
            }
            ctx.set_gpr(2, count);
        });

    runtime.register_hle("IoFileMgrForUser", 0x109F50BCu, // sceIoOpen
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_open(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x89AA9906u, // sceIoOpenAsync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_open_async(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x810C4BC3u, // sceIoClose
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_close(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x6A638D83u, // sceIoRead
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_read(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xA0B5A7C2u, // sceIoReadAsync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_read_async(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x35DBD746u, // sceIoWaitAsyncCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_wait_async_cb(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x27EB27B8u, // sceIoLseek
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_lseek(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xACE946E8u, // sceIoGetstat
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_getstat(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xB29DDF9Cu, // sceIoDopen
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dopen(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xE3EB004Cu, // sceIoDread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dread(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xEB092469u, // sceIoDclose
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dclose(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x54F5FB11u, // sceIoDevctl
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_devctl(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x63632449u, // sceIoIoctl
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_ioctl(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x42EC03ACu, // sceIoWrite
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_write(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x779103A0u, // sceIoRename
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_rename(rt, ctx); });

    runtime.register_hle("ModuleMgrForUser", 0x977DE386u, // sceKernelLoadModule
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { load_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x50F0C1ECu, // sceKernelStartModule
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { start_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0xD1FF982Au, // sceKernelStopModule
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { stop_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x2E0911AAu, // sceKernelUnloadModule
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { unload_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x8F2DF740u, // sceKernelStopUnloadSelfModuleWithStatus
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            stop_unload_self_module_with_status(rt, ctx);
        });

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

    runtime.register_hle("libfile", 0xD8E69C7Du, // tow-2 libfile export
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (!g_libfile_loaded) {
                ctx.set_gpr(2, 0xFFFFFFFFu);
                return;
            }
            // Call the real libfile export in an isolated context. The module
            // is loaded at kLibfileBase; its export is at base+0x10.
            psprecomp::AllegrexContext module_ctx = ctx;
            module_ctx.pc = kLibfileBase + 0x10u;
            module_ctx.set_gpr(28, g_libfile_gp);
            const std::uint32_t stack = g_libfile_stack_top - 0x100u;
            module_ctx.set_gpr(26, stack);
            module_ctx.set_gpr(29, stack);
            module_ctx.set_gpr(30, stack);
            module_ctx.set_gpr(31, kLibfileBase); // sentinel return
            if (!rt.invoke_isolated_aot(module_ctx.pc, module_ctx)) {
                ctx.set_gpr(2, 0xFFFFFFFFu);
                return;
            }
            ctx.set_gpr(2, module_ctx.gpr[2]);
            ctx.set_gpr(3, module_ctx.gpr[3]);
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

    // The disc is modelled as permanently present/ready/readable.
    runtime.register_hle("sceUmdUser", 0xAEE7404Du, // sceUmdRegisterUMDCallBack
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x46EBB729u, // sceUmdCheckMedium
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("sceUmdUser", 0x6B4A146Cu, // sceUmdGetDriveStat
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0x32u); });
    runtime.register_hle("sceUmdUser", 0x8EF08FCEu, // sceUmdWaitDriveStat
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x4A9E5E29u, // sceUmdWaitDriveStatCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x6AF9B50Au, // sceUmdWaitDriveStatWithTimer
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0xC6183D47u, // sceUmdActivate
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    runtime.register_hle("LoadExecForUser", 0x4AC57943u, // sceKernelRegisterExitCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("LoadExecForUser", 0x05572A5Fu, // sceKernelExitGame
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &) {
            rt.stop("sceKernelExitGame");
        });

    runtime.register_hle("ModuleMgrForUser", 0xF0A26395u, // sceKernelGetModuleId
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("ModuleMgrForUser", 0xD8B73127u, // sceKernelGetModuleIdByAddress
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t address = ctx.gpr[4];
            const bool in_main_module =
                address >= psprecomp::kDefaultPspUserLoadBase && address < g_module_end;
            ctx.set_gpr(2, in_main_module ? 1u : 0x80020130u);
        });

    const std::uint64_t interval = Scheduler::timeslice_interval();
    if (interval != 0u) {
        psprecomp::set_runtime_starvation_hook(&starvation_preempt, interval);
    }

    std::cout << "[tow2] scheduler and kernel objects initialized"
              << " (timeslice=" << interval << ")\n";
}

} // namespace tow2
