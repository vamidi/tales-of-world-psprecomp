#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"
#include "kernel/tow3_kernel_objects.hpp"

#include <cstdint>
#include <vector>

// Reverse-engineering diagnostics for Tales of the World: Radiant Mythology 3.
//
// Keeps the opt-in tracing tools out of the game-flow features. Every tool is
// address-driven by the caller, so the class contains no tow-3-specific guest
// address of its own:
//   * dispatch tracing: TRACE_PCS, TRACE_RA, TRACE_A0, TRACE_UID, TRACE_RET
//     and TRACE_CHAIN_FROM;
//   * per-frame memory watching: WATCH32 and DUMP_AT;
//   * startup word scan: SCAN_WORD;
//   * shutdown scheduler/kernel snapshot via report_threads().
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW3_TRACE_PCS=<list>       dispatch PCs (hex/dec, comma list)
//   PSPRECOMP_TOW3_TRACE_PCS_FROM_US=<us> only log after guest time
//   PSPRECOMP_TOW3_TRACE_RA=<list>        return addresses to log
//   PSPRECOMP_TOW3_TRACE_A0=<list>        a0 values to log callers of
//   PSPRECOMP_TOW3_TRACE_UID=<uid>        log dispatches of one thread
//   PSPRECOMP_TOW3_TRACE_UID_FROM_US=<us>
//   PSPRECOMP_TOW3_TRACE_RET=<list>       dispatch PCs whose v0 is logged
//   PSPRECOMP_TOW3_TRACE_RET_FROM_US=<us>
//   PSPRECOMP_TOW3_TRACE_CHAIN_FROM=<ra>  log chained calls from an RA
//                                         (single address or start-end range)
//   PSPRECOMP_TOW3_WATCH32=<list>         watch guest words each present
//   PSPRECOMP_TOW3_DUMP_AT=<us:addr:len,...> timed guest hex dumps
//   PSPRECOMP_TOW3_SCAN_WORD=<value>      scan startup RAM for a word
//   PSPRECOMP_TOW3_TRACE_LIMIT=<n>        max log lines (default 200)
namespace tow3::features::diagnostics {

class DiagnosticsFeature {
public:
    DiagnosticsFeature(Scheduler &scheduler, KernelObjects &kernel_objects,
                       const std::uint64_t &present_count);
    DiagnosticsFeature(const DiagnosticsFeature &) = delete;
    DiagnosticsFeature &operator=(const DiagnosticsFeature &) = delete;

    // Parses the environment and installs runtime hooks when tracing is on.
    void register_hooks();

    // Installs generated-function overrides. Tow-3 has no verified overrides
    // yet; feature-specific ones register through their own feature classes.
    void register_overrides(psprecomp::Runtime &runtime);

    // Optional startup probes (word scan). Called after arena setup.
    void run_startup_probes(psprecomp::Runtime &runtime,
                            std::uint32_t user_arena_start);

    // Per-frame memory probes (WATCH32, DUMP_AT).
    void on_frame(psprecomp::Runtime &runtime);

    // Shutdown scheduler/kernel snapshot.
    void report_threads();

private:
    struct DumpSpec {
        std::uint64_t at_us{};
        std::uint32_t address{};
        std::uint32_t length{};
        bool done{};
    };

    static void pre_dispatch_entry(psprecomp::Runtime &runtime,
                                   psprecomp::AllegrexContext &ctx,
                                   std::uint32_t dispatch_pc,
                                   std::int32_t thread_uid);
    static void post_dispatch_entry(psprecomp::Runtime &runtime,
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

    void pre_dispatch(psprecomp::Runtime &runtime,
                      const psprecomp::AllegrexContext &ctx,
                      std::uint32_t dispatch_pc, std::int32_t thread_uid);
    void post_dispatch(psprecomp::Runtime &runtime,
                       const psprecomp::AllegrexContext &ctx,
                       std::uint32_t dispatch_pc, std::int32_t thread_uid);
    void chained_pre(const psprecomp::AllegrexContext &ctx,
                     std::uint32_t target_pc, std::uint32_t native_depth);
    void chained_return(const psprecomp::AllegrexContext &ctx,
                        std::uint32_t target_pc, std::uint32_t native_depth);

    bool log_allowed(std::uint64_t &count, std::uint64_t limit) const;
    static bool contains(const std::vector<std::uint32_t> &values,
                         std::uint32_t value);

    void watch32_present(psprecomp::Runtime &runtime);
    void dump_at_present(psprecomp::Runtime &runtime);
    void scan_startup_word(psprecomp::Runtime &runtime,
                           std::uint32_t user_arena_start);

    Scheduler &scheduler_;
    KernelObjects &kernel_objects_;
    const std::uint64_t &present_count_;

    std::vector<std::uint32_t> trace_pcs_;
    std::uint64_t trace_pcs_from_us_ = 0u;
    std::vector<std::uint32_t> trace_ras_;
    std::vector<std::uint32_t> trace_a0s_;
    std::int32_t trace_uid_ = -1;
    std::uint64_t trace_uid_from_us_ = 0u;
    std::vector<std::uint32_t> trace_ret_;
    std::uint64_t trace_ret_from_us_ = 0u;
    bool has_chain_from_ = false;
    std::uint32_t chain_from_start_ = 0u;
    std::uint32_t chain_from_end_ = 0u;

    std::vector<std::uint32_t> watch32_addresses_;
    std::vector<std::uint32_t> watch32_last_;
    bool watch32_initialized_ = false;

    std::vector<DumpSpec> dump_specs_;

    std::uint64_t log_limit_ = 200u;
    std::uint64_t trace_pc_logged_ = 0u;
    std::uint64_t trace_ra_logged_ = 0u;
    std::uint64_t trace_a0_logged_ = 0u;
    std::uint64_t trace_uid_logged_ = 0u;
    std::uint64_t trace_ret_logged_ = 0u;
    std::uint64_t chain_logged_ = 0u;
    std::uint64_t watch32_logged_ = 0u;

    static DiagnosticsFeature *s_active_;
};

} // namespace tow3::features::diagnostics
