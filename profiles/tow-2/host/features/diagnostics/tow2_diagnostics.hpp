#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow2_scheduler.hpp"
#include "kernel/tow2_kernel_objects.hpp"
#include "features/gameplay/tow2_intro_movie.hpp"
#include "features/input/tow2_pad_input.hpp"
#include "features/gameplay/tow2_title_screen.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Reverse-engineering diagnostics and tracing hooks for Tales of the World:
// Radiant Mythology 2.
//
// This feature owns the opt-in instrumentation that is independent of the
// game-flow models:
//
//   * runtime pre/post dispatch and chained-call hooks:
//     SCENE_TRACE, SCENE_WATCH, TRACE_PCS, TRACE_RA, TRACE_A0, TRACE_UID,
//     TRACE_RET, TRACE_CHAIN_FROM;
//   * title/archive-open, container-drive, resolver and VFS probes run from
//     those hooks;
//   * per-frame memory probes invoked from sceDisplaySetFrameBuf:
//     MEM_DIFF, INPUT_STATE, WATCH32, SCAN_WORD_AT, DUMP_AT;
//   * generated-function diagnostic overrides:
//     SKIP_INVALID_FREE, TRACE_ASSET_START, SNDP_STUB_DIAG;
//   * startup pointer/word scans (SCAN_POINTERS, SCAN_WORD) and the
//     shutdown thread/kernel state report.
//
// Guest memory observed here
// --------------------------
//   0x08D14F2C  active scene pointer (u16 scene id at +4)
//   0x08D9B920  scene manager (vtable, +0x3BF0 id, +0x3BF4 impl,
//               +0x3BF8 callback) and managers queue at +520/+0x24/+0x28
//   0x08D4F120 / 0x08D4F0C0  VFS mount tables dumped by VFS_DUMP
//   0x08D14F10  title manager/pump/fade triple
//   0x09FA1100  player leader (TRACE_A0 target in examples)
//   0x08D4F6D0  pad word included in PC/UID traces
//   0x08C44B08  asset-container vtable scanned by container probes
//   0x08AE9C38  SceLibsndp notify stub observed by SNDP_STUB_DIAG
//
// Environment knobs (see the feature .cpp implementations for details)
// --------------------------------------------------------------------
//   PSPRECOMP_TOW2_SCENE_TRACE=1        log scene/movie/quest entry points
//   PSPRECOMP_TOW2_SCENE_WATCH=1        watch the active scene pointer/id
//   PSPRECOMP_TOW2_TRACE_PCS=...        trace dispatch PCs (pre hook)
//   PSPRECOMP_TOW2_TRACE_PCS_FROM_US=   only log after this scheduler time
//   PSPRECOMP_TOW2_TRACE_RA=...         trace return addresses
//   PSPRECOMP_TOW2_TRACE_A0=...         trace callers with object in a0
//   PSPRECOMP_TOW2_TRACE_UID=...        trace one thread uid (optional range)
//   PSPRECOMP_TOW2_TRACE_RET=...        trace v0 return values (post hook)
//   PSPRECOMP_TOW2_TRACE_RET_FROM_US=   only log returns after this time
//   PSPRECOMP_TOW2_TRACE_CHAIN_FROM=... trace chained calls in an RA range
//   PSPRECOMP_TOW2_DRIVE_CONTAINER=1    arm the container-drive diagnostic
//   PSPRECOMP_TOW2_STATE_WATCH=1        watch container state at +1228
//   PSPRECOMP_TOW2_RESOLVE=...          probe the VFS resolver path
//   PSPRECOMP_TOW2_VFS_CHECK=1          probe the VFS mount table
//   PSPRECOMP_TOW2_VFS_DUMP=1           dump VFS mount tables at shutdown
//   PSPRECOMP_TOW2_MEM_DIFF=...         timestamped memory snapshot diff
//   PSPRECOMP_TOW2_INPUT_STATE[=addr]   watch a cached input-state word
//   PSPRECOMP_TOW2_WATCH32=...          watch comma-separated guest words
//   PSPRECOMP_TOW2_SCAN_WORD_AT=...     one-shot present-time word scan
//   PSPRECOMP_TOW2_SCAN_WORD_AT_US=...  scan trigger time (default 12 s)
//   PSPRECOMP_TOW2_DUMP_AT=...          one-shot timed hex dumps
//   PSPRECOMP_TOW2_SKIP_INVALID_FREE=1  guard the generated free()
//   PSPRECOMP_TOW2_TRACE_ASSET_START=1  trace 0x08A5FA28 asset starts
//   PSPRECOMP_TOW2_SNDP_STUB_DIAG=1     trace the 0x08AE9C38 notify stub
//   PSPRECOMP_TOW2_SCAN_POINTERS=1      scan startup code for known pointers
//   PSPRECOMP_TOW2_SCAN_WORD=...        scan startup RAM for word values
//   PSPRECOMP_TOW2_EXIT_DIAG=1          log time/presents at process exit
//   PSPRECOMP_TOW2_TITLE_VTABLE=1       dump title/container vtables at exit
//   PSPRECOMP_TOW2_FIND_CONTAINER=1     find asset containers at exit
//   PSPRECOMP_TOW2_PPT_SCAN=1           find title texture patterns at exit
namespace tow2::features::diagnostics {

class DiagnosticsFeature {
public:
    // Used by the scene open-trace to inspect .arc archives through the HLE
    // core's EZBIND reader without coupling this feature to its implementation.
    using ArchiveInspector = void (*)(const std::filesystem::path &host_path,
                                      const std::string &psp_path);

    DiagnosticsFeature(Scheduler &scheduler,
                       KernelObjects &kernel_objects,
                       pad_input::PadInputFeature &pad_input,
                       const title_screen::TitleScreenFeature &title_screen,
                       intro_movie::IntroMovieFeature &intro_movie,
                       const std::uint64_t &present_count);
    DiagnosticsFeature(const DiagnosticsFeature &) = delete;
    DiagnosticsFeature &operator=(const DiagnosticsFeature &) = delete;

    void set_archive_inspector(ArchiveInspector inspector);

    // Installs dispatch/chained hooks, exit diagnostics and optional runtime
    // setup. Must be called once from register_hle before the runtime starts.
    void register_hooks();

    // Installs the opt-in generated-function diagnostic overrides. Must run
    // after the generated registry exists.
    void register_overrides(psprecomp::Runtime &runtime);

    // Startup pointer/word scans. Called from register_hle after the arena
    // start is known.
    void run_startup_probes(psprecomp::Runtime &runtime,
                            std::uint32_t user_arena_start);

    // Per-frame memory probes (sceDisplaySetFrameBuf).
    void on_frame(psprecomp::Runtime &runtime);

    // Called when the title mount thread has started: arms the one-shot
    // container-drive diagnostic when PSPRECOMP_TOW2_DRIVE_CONTAINER is set.
    void on_title_mount_started();

    // Shutdown scheduler/kernel/movie report invoked by tow2::report_threads.
    void report_threads();

private:
    // Raw hook entry trampolines required by the runtime hook setters.
    static void scene_caller_entry(psprecomp::Runtime &runtime,
                                   psprecomp::AllegrexContext &ctx,
                                   std::uint32_t dispatch_pc,
                                   std::int32_t thread_uid);
    static void scene_watch_entry(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx,
                                  std::uint32_t dispatch_pc,
                                  std::int32_t thread_uid);
    static void chained_pre_entry(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx,
                                  std::uint32_t target_pc,
                                  std::uint32_t native_depth);
    static void chained_return_entry(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx,
                                     std::uint32_t target_pc,
                                     std::uint32_t native_depth);

    // Raw generated-function override entry trampolines.
    static void free_guard_entry(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);
    static void asset_start_trace_entry(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx);
    static void sndp_stub_trace_entry(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx);

    void scene_caller_hook(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx,
                           std::uint32_t dispatch_pc,
                           std::int32_t thread_uid);
    void scene_watch_hook(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx,
                          std::uint32_t dispatch_pc,
                          std::int32_t thread_uid);
    void chained_call_pre_hook(psprecomp::Runtime &runtime,
                               psprecomp::AllegrexContext &ctx,
                               std::uint32_t target_pc,
                               std::uint32_t native_depth);
    void chained_call_return_hook(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx,
                                  std::uint32_t target_pc,
                                  std::uint32_t native_depth);

    // Environment configuration parsed once in register_hooks().
    void load_trace_config();
    void load_trace_uid_config();
    void load_chain_from_config();

    // Pre-dispatch diagnostics; each handles one filter.
    void trace_filtered_pcs(psprecomp::Runtime &runtime,
                            const psprecomp::AllegrexContext &ctx,
                            std::uint32_t dispatch_pc,
                            std::int32_t thread_uid);
    void trace_return_addresses(const psprecomp::AllegrexContext &ctx,
                                std::uint32_t dispatch_pc,
                                std::int32_t thread_uid);
    void trace_object_callers(const psprecomp::AllegrexContext &ctx,
                              std::uint32_t dispatch_pc,
                              std::int32_t thread_uid);
    void trace_thread_uid(psprecomp::Runtime &runtime,
                          const psprecomp::AllegrexContext &ctx,
                          std::uint32_t dispatch_pc,
                          std::int32_t thread_uid);
    void trace_scene_events(psprecomp::Runtime &runtime,
                            const psprecomp::AllegrexContext &ctx,
                            std::uint32_t dispatch_pc,
                            std::int32_t thread_uid);
    void trace_title_caller(const psprecomp::AllegrexContext &ctx,
                            std::uint32_t dispatch_pc,
                            std::int32_t thread_uid);
    void trace_scene_callers(const psprecomp::AllegrexContext &ctx,
                             std::uint32_t dispatch_pc,
                             std::int32_t thread_uid);
    void note_asset_owner(const psprecomp::AllegrexContext &ctx,
                          std::int32_t thread_uid);
    void trace_archive_open(psprecomp::Runtime &runtime,
                            const psprecomp::AllegrexContext &ctx,
                            std::int32_t thread_uid);
    void dump_title_mount_list(psprecomp::Runtime &runtime,
                               std::uint32_t manager);
    void dump_title_arc_list(psprecomp::Runtime &runtime,
                             std::uint32_t manager);
    void inspect_open_archive(psprecomp::Runtime &runtime,
                              const std::string &path);
    void trace_scene_caller_pcs(const psprecomp::AllegrexContext &ctx,
                                std::uint32_t dispatch_pc,
                                std::int32_t thread_uid);
    void run_container_diagnostics(psprecomp::Runtime &runtime,
                                   const psprecomp::AllegrexContext &ctx);
    void run_resolver_probe(psprecomp::Runtime &runtime,
                            const psprecomp::AllegrexContext &ctx,
                            const char *query);
    void write_resolver_query(psprecomp::Runtime &runtime, const char *query);
    void dump_resolver_manager(psprecomp::Runtime &runtime,
                               std::uint32_t manager);
    struct VfsProbeResult {
        bool manager_ok = false;
        bool find_ok = false;
        std::uint32_t manager = 0u;
        std::uint32_t find = 0u;
    };
    VfsProbeResult probe_vfs_entry(psprecomp::Runtime &runtime,
                                   const psprecomp::AllegrexContext &ctx);
    void run_vfs_check(psprecomp::Runtime &runtime,
                       const psprecomp::AllegrexContext &ctx);
    void dump_vfs_list(psprecomp::Runtime &runtime, std::uint32_t manager);
    void dump_vfs_node(psprecomp::Runtime &runtime, std::uint32_t node);
    void dump_container_sprites(psprecomp::Runtime &runtime);
    void dump_mount_child_objects(psprecomp::Runtime &runtime,
                                  std::uint32_t node);
    void watch_container_state(psprecomp::Runtime &runtime,
                               std::int32_t thread_uid);
    void trace_return_value(const psprecomp::AllegrexContext &ctx,
                            std::uint32_t dispatch_pc,
                            std::int32_t thread_uid);
    void watch_scene_pointer(psprecomp::Runtime &runtime,
                             std::uint32_t dispatch_pc,
                             std::int32_t thread_uid);
    void trace_chain_from(const psprecomp::AllegrexContext &ctx,
                          std::uint32_t target_pc);
    void trace_chained_pcs(const psprecomp::AllegrexContext &ctx,
                           std::uint32_t target_pc,
                           std::uint32_t native_depth);
    void write_a0_summary() const;

    // Per-frame probes and generated-function override implementations.
    void mem_diff_present(psprecomp::Runtime &runtime);
    void input_state_present(psprecomp::Runtime &runtime);
    void watch32_present(psprecomp::Runtime &runtime);
    void scan_word_present(psprecomp::Runtime &runtime);
    struct DumpSpec {
        std::uint64_t at_us;
        std::uint32_t address;
        std::uint32_t length;
        bool done;
    };
    void dump_at_present(psprecomp::Runtime &runtime);
    void free_guard(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void asset_start_trace(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);
    void sndp_stub_trace(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx);

    // Trace filters parsed in register_hooks().
    std::vector<std::uint32_t> trace_pcs_;
    std::uint64_t trace_pcs_from_us_ = 0u;
    std::vector<std::uint32_t> trace_ras_;
    std::vector<std::uint32_t> trace_a0s_;
    int trace_uid_ = -1;
    std::uint64_t trace_uid_from_us_ = 0u;
    std::uint64_t trace_uid_count_ = 0u;
    bool scene_trace_ = false;
    std::vector<std::uint32_t> trace_ret_;
    std::uint64_t trace_ret_from_us_ = 0u;
    std::uint32_t chain_from_start_ = 0u;
    std::uint32_t chain_from_end_ = 0u;

    // TRACE_A0 per-call-site counters summarized once at process exit.
    struct A0Site {
        std::uint32_t pc;
        std::uint32_t ra;
        std::uint64_t count;
    };
    std::vector<A0Site> a0_sites_;
    bool a0_summary_installed_ = false;

    // Diagnostics counters/one-shot latches.
    std::uint64_t trace_pc_logged_ = 0u;
    std::uint64_t trace_ra_logged_ = 0u;
    std::uint64_t trace_uid_logged_ = 0u;
    std::uint64_t drain_checks_ = 0u;
    std::uint32_t scene_trace_logged_ = 0u;
    bool title_caller_logged_ = false;
    bool title_archive_dumped_ = false;
    std::uint64_t scene_caller_logged_ = 0u;
    std::uint64_t chain_from_logged_ = 0u;
    std::uint64_t chain_pc_logged_ = 0u;
    std::uint64_t trace_ret_logged_ = 0u;
    std::uint64_t chain_ret_logged_ = 0u;

    // Scene/container watch state.
    std::uint32_t scene_watch_address_ = 0u;
    std::uint32_t scene_watch_value_ = 0xFFFFFFFFu;
    std::uint32_t asset_owner_ = 0u;
    int drive_container_countdown_ = -1;
    std::uint32_t watched_container_ = 0u;
    std::uint32_t last_container_state_ = 0xFFFFFFFFu;
    std::uint32_t state_prev_pc_ = 0u;

    // MEM_DIFF state.
    bool mem_diff_parsed_ = false;
    bool mem_diff_enabled_ = false;
    std::uint64_t mem_diff_start_us_ = 0u;
    std::uint64_t mem_diff_end_us_ = 0u;
    std::uint32_t mem_diff_address_ = 0x08D00000u;
    std::uint32_t mem_diff_length_ = 0x00300000u;
    std::vector<std::uint8_t> mem_diff_snapshot_;
    bool mem_diff_done_ = false;

    // INPUT_STATE state.
    bool input_state_parsed_ = false;
    bool input_state_enabled_ = false;
    std::uint32_t input_state_global_ = 0u;
    std::uint32_t input_state_last_ptr_ = 0xFFFFFFFFu;
    std::uint32_t input_state_last_mask_ = 0xFFFFFFFFu;

    // WATCH32 state.
    bool watch32_parsed_ = false;
    std::vector<std::uint32_t> watch32_addresses_;
    std::vector<std::uint32_t> watch32_last_;

    // SCAN_WORD_AT state.
    bool scan_word_parsed_ = false;
    bool scan_word_done_ = false;
    std::uint64_t scan_word_at_us_ = 12000000u;
    std::vector<std::uint32_t> scan_word_targets_;

    // DUMP_AT state.
    std::vector<DumpSpec> dump_specs_;
    bool dump_parsed_ = false;
    bool dump_all_done_ = false;

    // Generated-function override diagnostics.
    bool skip_invalid_free_ = false;
    std::uint64_t invalid_free_skipped_ = 0u;
    int asset_start_logged_ = 0;
    std::uint32_t sndp_logs_ = 0u;

    Scheduler &scheduler_;
    KernelObjects &kernel_objects_;
    pad_input::PadInputFeature &pad_input_;
    const title_screen::TitleScreenFeature &title_screen_;
    intro_movie::IntroMovieFeature &intro_movie_;
    const std::uint64_t &present_count_;
    ArchiveInspector inspect_archive_ = nullptr;

    static DiagnosticsFeature *s_active_;
};

} // namespace tow2::features::diagnostics
