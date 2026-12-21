// Diagnostics and tracing hooks for ToW2. See tow2_diagnostics.hpp for the
// guest memory observed and the environment switches.
#include "tow2_diagnostics.hpp"

#include "tow2_env.hpp"
#include "tow2_isolated_aot.hpp"

#include "generated_units.hpp"
#include "psprecomp/common.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <span>
#include <string>
#include <vector>

namespace tow2::features::diagnostics {
namespace {

// Sentinel `ra` for synchronous isolated guest calls (never a registered PC).
constexpr std::uint32_t kIsolatedReturnSentinel = 0xDEADBEEFu;

// Guest scratch buffer used to stage the RESOLVE probe path string.
constexpr std::uint32_t kResolverQueryBuffer = 0x08C24000u;

// Parses a comma/space-separated list of guest addresses from an environment
// variable. Shared by the TRACE_*/WATCH32/SCAN_WORD_AT filters.
std::vector<std::uint32_t> parse_u32_list_env(const char *name) {
    std::vector<std::uint32_t> targets;
    const char *text = tow2::env_value(name);
    if (text == nullptr || *text == '\0') return targets;
    const char *cursor = text;
    while (*cursor != '\0') {
        while (*cursor == ',' || *cursor == ' ' || *cursor == '\n') ++cursor;
        if (*cursor == '\0') break;
        char *end = nullptr;
        const unsigned long value = std::strtoul(cursor, &end, 0);
        if (end == cursor) break;
        targets.push_back(static_cast<std::uint32_t>(value));
        cursor = end;
    }
    return targets;
}

std::uint64_t env_u64_or_zero(const char *name) {
    const char *text = tow2::env_value(name);
    return text != nullptr
               ? static_cast<std::uint64_t>(std::strtoull(text, nullptr, 0))
               : std::uint64_t{0u};
}

} // namespace

DiagnosticsFeature *DiagnosticsFeature::s_active_ = nullptr;

DiagnosticsFeature::DiagnosticsFeature(
    Scheduler &scheduler,
    KernelObjects &kernel_objects,
    pad_input::PadInputFeature &pad_input,
    const title_screen::TitleScreenFeature &title_screen,
    intro_movie::IntroMovieFeature &intro_movie,
    const std::uint64_t &present_count)
    : skip_invalid_free_(tow2::env_present("PSPRECOMP_TOW2_SKIP_INVALID_FREE")),
      scheduler_(scheduler),
      kernel_objects_(kernel_objects),
      pad_input_(pad_input),
      title_screen_(title_screen),
      intro_movie_(intro_movie),
      present_count_(present_count) {}

void DiagnosticsFeature::register_overrides(psprecomp::Runtime &runtime) {
    if (tow2::env_present("PSPRECOMP_TOW2_SKIP_INVALID_FREE")) {
        runtime.register_function(0x08A7680Cu, &DiagnosticsFeature::free_guard_entry,
                                  "tow2_free_guard");
    }
    if (tow2::env_present("PSPRECOMP_TOW2_TRACE_ASSET_START")) {
        runtime.register_function(0x08A5FA28u, &DiagnosticsFeature::asset_start_trace_entry,
                                  "tow2_asset_start_trace");
    }
    if (tow2::env_present("PSPRECOMP_TOW2_SNDP_STUB_DIAG")) {
        runtime.register_function(0x08AE9C38u, &DiagnosticsFeature::sndp_stub_trace_entry,
                                  "tow2_sndp_stub_trace");
    }
}

void DiagnosticsFeature::on_frame(psprecomp::Runtime &runtime) {
    mem_diff_present(runtime);
    input_state_present(runtime);
    watch32_present(runtime);
    scan_word_present(runtime);
    dump_at_present(runtime);
}

void DiagnosticsFeature::free_guard_entry(psprecomp::Runtime &runtime,
                                          psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->free_guard(runtime, ctx);
}

void DiagnosticsFeature::asset_start_trace_entry(psprecomp::Runtime &runtime,
                                                 psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->asset_start_trace(runtime, ctx);
}

void DiagnosticsFeature::sndp_stub_trace_entry(psprecomp::Runtime &runtime,
                                               psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->sndp_stub_trace(runtime, ctx);
}

void DiagnosticsFeature::set_archive_inspector(ArchiveInspector inspector) {
    inspect_archive_ = inspector;
}

void DiagnosticsFeature::on_title_mount_started() {
    if (tow2::env_present("PSPRECOMP_TOW2_DRIVE_CONTAINER"))
        drive_container_countdown_ = 20000;
}

void DiagnosticsFeature::register_hooks() {
    s_active_ = this;
    load_trace_config();
    if (tow2::env_present("PSPRECOMP_TOW2_EXIT_DIAG")) {
        std::atexit([] {
            if (s_active_ != nullptr) {
                std::cerr << "[tow2-exit] t_us=" << s_active_->scheduler_.now_us()
                          << " presents=" << s_active_->present_count_ << "\n";
            }
        });
    }
    if (tow2::env_present("PSPRECOMP_TOW2_SCENE_WATCH") ||
        tow2::env_present("PSPRECOMP_TOW2_SCENE_TRACE") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_PCS") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_RET") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_UID") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_RA") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_A0")) {
        psprecomp::set_runtime_pre_dispatch_hook(&DiagnosticsFeature::scene_caller_entry);
        if (tow2::env_present("PSPRECOMP_TOW2_SCENE_WATCH") ||
            tow2::env_present("PSPRECOMP_TOW2_SCENE_TRACE") ||
            tow2::env_present("PSPRECOMP_TOW2_TRACE_RET"))
            psprecomp::set_runtime_post_dispatch_hook(&DiagnosticsFeature::scene_watch_entry);
    }
    if (tow2::env_present("PSPRECOMP_TOW2_TRACE_RET"))
        psprecomp::set_runtime_post_chained_call_hook(&DiagnosticsFeature::chained_return_entry);
    if (tow2::env_present("PSPRECOMP_TOW2_TRACE_PCS") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_CHAIN_FROM"))
        psprecomp::set_runtime_pre_chained_call_hook(&DiagnosticsFeature::chained_pre_entry);
}

void DiagnosticsFeature::load_trace_config() {
    trace_pcs_ = parse_u32_list_env("PSPRECOMP_TOW2_TRACE_PCS");
    trace_pcs_from_us_ = env_u64_or_zero("PSPRECOMP_TOW2_TRACE_PCS_FROM_US");
    trace_ras_ = parse_u32_list_env("PSPRECOMP_TOW2_TRACE_RA");
    trace_a0s_ = parse_u32_list_env("PSPRECOMP_TOW2_TRACE_A0");
    load_trace_uid_config();
    scene_trace_ = tow2::env_present("PSPRECOMP_TOW2_SCENE_TRACE");
    trace_ret_ = parse_u32_list_env("PSPRECOMP_TOW2_TRACE_RET");
    trace_ret_from_us_ = env_u64_or_zero("PSPRECOMP_TOW2_TRACE_RET_FROM_US");
    load_chain_from_config();
}

void DiagnosticsFeature::load_trace_uid_config() {
    // TRACE_UID accepts:
    //   <uid>             -> no log lines (legacy parse yields count 0)
    //   <uid>:<from_us>   -> log up to 200 matches after from_us
    //   <uid>:<from_us>:<limit> -> log up to limit matches after from_us
    const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_UID");
    if (text == nullptr || *text == '\0') {
        trace_uid_ = -1;
        trace_uid_from_us_ = 0u;
        trace_uid_count_ = 0u;
        return;
    }
    trace_uid_ = std::atoi(text);
    const char *first_colon = std::strchr(text, ':');
    trace_uid_from_us_ =
        first_colon != nullptr
            ? static_cast<std::uint64_t>(std::strtoull(first_colon + 1, nullptr, 0))
            : std::uint64_t{0u};
    if (first_colon == nullptr) {
        trace_uid_count_ = 0u;
        return;
    }
    const char *second_colon = std::strchr(first_colon + 1, ':');
    trace_uid_count_ =
        second_colon != nullptr
            ? static_cast<std::uint64_t>(std::strtoull(second_colon + 1, nullptr, 0))
            : std::uint64_t{200u};
}

void DiagnosticsFeature::load_chain_from_config() {
    const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_CHAIN_FROM");
    if (text == nullptr || *text == '\0') {
        chain_from_start_ = 0u;
        chain_from_end_ = 0u;
        return;
    }
    chain_from_start_ =
        static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
    const char *colon = std::strchr(text, ':');
    chain_from_end_ =
        colon != nullptr
            ? static_cast<std::uint32_t>(std::strtoul(colon + 1, nullptr, 0))
            : 0u;
}

// Raw hook trampolines: forward the runtime hook calls to the active feature.
void DiagnosticsFeature::scene_caller_entry(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx,
                                      std::uint32_t dispatch_pc,
                                      std::int32_t thread_uid) {
    if (s_active_ != nullptr)
        s_active_->scene_caller_hook(runtime, ctx, dispatch_pc, thread_uid);
}

void DiagnosticsFeature::scene_watch_entry(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx,
                                     std::uint32_t dispatch_pc,
                                     std::int32_t thread_uid) {
    if (s_active_ != nullptr)
        s_active_->scene_watch_hook(runtime, ctx, dispatch_pc, thread_uid);
}

void DiagnosticsFeature::chained_pre_entry(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx,
                                     std::uint32_t target_pc,
                                     std::uint32_t native_depth) {
    if (s_active_ != nullptr)
        s_active_->chained_call_pre_hook(runtime, ctx, target_pc, native_depth);
}

void DiagnosticsFeature::chained_return_entry(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx,
                                        std::uint32_t target_pc,
                                        std::uint32_t native_depth) {
    if (s_active_ != nullptr)
        s_active_->chained_call_return_hook(runtime, ctx, target_pc, native_depth);
}

void DiagnosticsFeature::scene_caller_hook(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx,
                                     std::uint32_t dispatch_pc,
                                     std::int32_t thread_uid) {
    trace_filtered_pcs(runtime, ctx, dispatch_pc, thread_uid);
    trace_return_addresses(ctx, dispatch_pc, thread_uid);
    trace_object_callers(ctx, dispatch_pc, thread_uid);
    trace_thread_uid(runtime, ctx, dispatch_pc, thread_uid);
    trace_scene_events(runtime, ctx, dispatch_pc, thread_uid);
    trace_title_caller(ctx, dispatch_pc, thread_uid);
    trace_scene_callers(ctx, dispatch_pc, thread_uid);
    if (dispatch_pc == 0x0881C224u && asset_owner_ == 0u)
        note_asset_owner(ctx, thread_uid);
    if (dispatch_pc == 0x08A59C10u)
        trace_archive_open(runtime, ctx, thread_uid);
    trace_scene_caller_pcs(ctx, dispatch_pc, thread_uid);
    run_container_diagnostics(runtime, ctx);
    watch_container_state(runtime, thread_uid);
    state_prev_pc_ = dispatch_pc;
}

void DiagnosticsFeature::trace_filtered_pcs(psprecomp::Runtime &runtime,
                                      const psprecomp::AllegrexContext &ctx,
                                      std::uint32_t dispatch_pc,
                                      std::int32_t thread_uid) {
    if (trace_pcs_.empty()) return;
    for (const std::uint32_t target : trace_pcs_) {
        if (dispatch_pc != target) continue;
        if (scheduler_.now_us() >= trace_pcs_from_us_ &&
            trace_pc_logged_++ < 2000u) {
            std::uint32_t pad = 0u;
            if (runtime.memory().contains(0x08D4F6D0u, 4u))
                pad = runtime.memory().load32(0x08D4F6D0u);
            std::cerr << "[tow2-pc] pc=" << psprecomp::hex32(dispatch_pc)
                      << " uid=" << thread_uid
                      << " t_us=" << scheduler_.now_us()
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7])
                      << " pad=" << psprecomp::hex32(pad) << "\n";
        }
        break;
    }
}

void DiagnosticsFeature::trace_return_addresses(const psprecomp::AllegrexContext &ctx,
                                          std::uint32_t dispatch_pc,
                                          std::int32_t thread_uid) {
    if (trace_ras_.empty()) return;
    for (const std::uint32_t target : trace_ras_) {
        if (ctx.gpr[31] != target) continue;
        if (trace_ra_logged_++ < 400u) {
            std::cerr << "[tow2-ra] pc=" << psprecomp::hex32(dispatch_pc)
                      << " uid=" << thread_uid
                      << " t_us=" << scheduler_.now_us()
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
        }
        break;
    }
}

// Log every guest function that is entered with one of the listed objects
// in a0, i.e. every caller/method of that object. This is how a state
// machine's update entry and its call sites are located without guessing.
//   PSPRECOMP_TOW2_TRACE_A0="0x08DA0880,0x09FA1100"
void DiagnosticsFeature::trace_object_callers(const psprecomp::AllegrexContext &ctx,
                                        std::uint32_t dispatch_pc,
                                        std::int32_t thread_uid) {
    if (trace_a0s_.empty()) return;
    for (const std::uint32_t target : trace_a0s_) {
        if (ctx.gpr[4] != target) continue;
        if (!a0_summary_installed_) {
            a0_summary_installed_ = true;
            std::atexit([] {
                if (s_active_ != nullptr) s_active_->write_a0_summary();
            });
        }
        A0Site *site = nullptr;
        for (A0Site &candidate : a0_sites_) {
            if (candidate.pc == dispatch_pc) {
                site = &candidate;
                break;
            }
        }
        if (site == nullptr) {
            a0_sites_.push_back(A0Site{dispatch_pc, ctx.gpr[31], 0u});
            site = &a0_sites_.back();
        }
        const std::uint64_t seen = ++site->count;
        if (seen <= 3u || seen % 500u == 0u) {
            std::cerr << "[tow2-a0] object=" << psprecomp::hex32(target)
                      << " pc=" << psprecomp::hex32(dispatch_pc)
                      << " calls=" << seen
                      << " uid=" << thread_uid
                      << " t_us=" << scheduler_.now_us()
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
        }
        break;
    }
}

void DiagnosticsFeature::write_a0_summary() const {
    std::cerr << "[tow2-a0] summary sites=" << a0_sites_.size() << "\n";
    for (const A0Site &site : a0_sites_) {
        std::cerr << "[tow2-a0]   pc=" << psprecomp::hex32(site.pc)
                  << " ra=" << psprecomp::hex32(site.ra)
                  << " calls=" << site.count << "\n";
    }
}

void DiagnosticsFeature::trace_thread_uid(psprecomp::Runtime &runtime,
                                    const psprecomp::AllegrexContext &ctx,
                                    std::uint32_t dispatch_pc,
                                    std::int32_t thread_uid) {
    if (trace_uid_ < 0 || thread_uid != trace_uid_ ||
        scheduler_.now_us() < trace_uid_from_us_) {
        return;
    }
    if (trace_uid_logged_++ >= trace_uid_count_) return;
    std::uint32_t pad = 0u;
    if (runtime.memory().contains(0x08D4F6D0u, 4u))
        pad = runtime.memory().load32(0x08D4F6D0u);
    std::cerr << "[tow2-uid] pc=" << psprecomp::hex32(dispatch_pc)
              << " uid=" << thread_uid
              << " t_us=" << scheduler_.now_us()
              << " ra=" << psprecomp::hex32(ctx.gpr[31])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " a1=" << psprecomp::hex32(ctx.gpr[5])
              << " a2=" << psprecomp::hex32(ctx.gpr[6])
              << " a3=" << psprecomp::hex32(ctx.gpr[7])
              << " pad=" << psprecomp::hex32(pad) << "\n";
}

void DiagnosticsFeature::trace_scene_events(psprecomp::Runtime &runtime,
                                      const psprecomp::AllegrexContext &ctx,
                                      std::uint32_t dispatch_pc,
                                      std::int32_t thread_uid) {
    if (!scene_trace_) return;
    const bool interesting =
        dispatch_pc == 0x088206A0u ||   // movie scene entry
        dispatch_pc == 0x08A487D0u ||   // start movie (manager, path)
        dispatch_pc == 0x08814AECu ||   // install quest/scene fields
        dispatch_pc == 0x08814628u ||   // tear down quest/scene
        dispatch_pc == 0x08AC1308u ||   // get movie manager
        dispatch_pc == 0x08AC1350u ||   // get pump object
        dispatch_pc == 0x08A4AE08u;     // title drain: queue busy check
    if (dispatch_pc == 0x08A4AE08u) {
        ++drain_checks_;
        if (drain_checks_ % 2000u == 0u) {
            const std::uint32_t manager = ctx.gpr[4];
            const std::uint32_t queue = manager + 520u;
            std::uint32_t head = 0u;
            std::uint32_t tail = 0u;
            if (runtime.memory().contains(queue + 0x24u, 8u)) {
                head = runtime.memory().load32(queue + 0x24u);
                tail = runtime.memory().load32(queue + 0x28u);
            }
            std::cerr << "[tow2-scene-trace] drain checks=" << drain_checks_
                      << " frame=" << present_count_
                      << " manager=" << psprecomp::hex32(manager)
                      << " head=" << psprecomp::hex32(head)
                      << " tail=" << psprecomp::hex32(tail)
                      << " pending=" << (head != tail ? 1 : 0) << "\n";
        }
    }
    if (interesting) {
        if (scene_trace_logged_++ < 400u) {
            std::cerr << "[tow2-scene-trace] pc="
                      << psprecomp::hex32(dispatch_pc)
                      << " frame=" << present_count_
                      << " uid=" << thread_uid
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7])
                      << "\n";
        }
    }
}

void DiagnosticsFeature::trace_title_caller(const psprecomp::AllegrexContext &ctx,
                                      std::uint32_t dispatch_pc,
                                      std::int32_t thread_uid) {
    if (dispatch_pc != 0x08A5FDBCu || title_caller_logged_) return;
    title_caller_logged_ = true;
    std::cerr << "[tow2-title] 0x08A5FDBC caller ra="
              << psprecomp::hex32(ctx.gpr[31])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " a1=" << psprecomp::hex32(ctx.gpr[5])
              << " uid=" << thread_uid << "\n";
}

void DiagnosticsFeature::trace_scene_callers(const psprecomp::AllegrexContext &ctx,
                                       std::uint32_t dispatch_pc,
                                       std::int32_t thread_uid) {
    if (dispatch_pc != 0x08814848u && dispatch_pc != 0x08817AD0u) return;
    std::cerr << "[tow2-scene-caller] pc="
              << psprecomp::hex32(dispatch_pc)
              << " ra=" << psprecomp::hex32(ctx.gpr[31])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " a1=" << psprecomp::hex32(ctx.gpr[5])
              << " uid=" << thread_uid << "\n";
}

void DiagnosticsFeature::note_asset_owner(const psprecomp::AllegrexContext &ctx,
                                    std::int32_t thread_uid) {
    asset_owner_ = ctx.gpr[4];
    std::cerr << "[tow2-asset-owner] this="
              << psprecomp::hex32(asset_owner_)
              << " ra=" << psprecomp::hex32(ctx.gpr[31])
              << " uid=" << thread_uid << "\n";
}

void DiagnosticsFeature::trace_archive_open(psprecomp::Runtime &runtime,
                                      const psprecomp::AllegrexContext &ctx,
                                      std::int32_t thread_uid) {
    std::string path;
    if (ctx.gpr[5] != 0u && runtime.memory().contains(ctx.gpr[5], 1u)) {
        path = runtime.memory().read_c_string(ctx.gpr[5], 256u);
    }
    std::uint32_t caller = 0u;
    if (runtime.memory().contains(ctx.gpr[29] + 8u, 4u))
        caller = runtime.memory().load32(ctx.gpr[29] + 8u);
    std::cerr << "[tow2-open] path=\"" << path << "\" ra="
              << psprecomp::hex32(ctx.gpr[31])
              << " caller=" << psprecomp::hex32(caller)
              << " uid=" << thread_uid
              << " frame=" << present_count_
              << " t_us=" << scheduler_.now_us() << "\n";
    if (path.rfind("TitleArchive/", 0) == 0) {
        if (!title_archive_dumped_) {
            title_archive_dumped_ = true;
            const std::uint32_t manager = ctx.gpr[4];
            std::cerr << "[tow2-mount] manager=" << psprecomp::hex32(manager)
                      << " guest_buffer="
                      << psprecomp::hex32(title_screen_.title_archive_buffer())
                      << " bytes=" << title_screen_.title_archive_bytes() << "\n";
            if (manager != 0u &&
                runtime.memory().contains(manager + 16u, 8u)) {
                dump_title_mount_list(runtime, manager);
            }
        }
    }
    if (path == "title/title.arc") {
        const std::uint32_t manager = ctx.gpr[4];
        std::cerr << "[tow2-arc] manager=" << psprecomp::hex32(manager)
                  << " guest_buffer="
                  << psprecomp::hex32(title_screen_.title_archive_buffer()) << "\n";
        if (manager != 0u &&
            runtime.memory().contains(manager + 16u, 8u)) {
            dump_title_arc_list(runtime, manager);
        }
    }
    if (path.size() > 4u &&
        path.compare(path.size() - 4u, 4u, ".arc") == 0) {
        inspect_open_archive(runtime, path);
    }
}

void DiagnosticsFeature::dump_title_mount_list(psprecomp::Runtime &runtime,
                                         std::uint32_t manager) {
    std::uint32_t node = runtime.memory().load32(manager + 16u);
    const std::uint32_t sentinel = manager + 16u;
    for (int pass = 0; pass < 8 && node != 0u &&
                        node != sentinel; ++pass) {
        if (!runtime.memory().contains(node, 12u)) break;
        const std::uint32_t name =
            runtime.memory().load32(node + 8u);
        std::string node_name;
        if (name != 0u && runtime.memory().contains(name, 1u)) {
            node_name = runtime.memory().read_c_string(name, 64u);
        }
        std::cerr << "[tow2-mount] node="
                  << psprecomp::hex32(node) << " name=\""
                  << node_name << "\"";
        if (runtime.memory().contains(name + 264u, 4u)) {
            const std::uint32_t source =
                runtime.memory().load32(name + 264u);
            std::cerr << " src=" << psprecomp::hex32(source);
            if (source != 0u &&
                runtime.memory().contains(source, 48u)) {
                for (std::uint32_t k = 0; k < 12u; ++k) {
                    std::cerr << " "
                              << psprecomp::hex32(
                                     runtime.memory().load32(
                                         source + k * 4u));
                }
            }
        }
        std::cerr << "\n";
        node = runtime.memory().load32(node);
    }
}

void DiagnosticsFeature::dump_title_arc_list(psprecomp::Runtime &runtime,
                                       std::uint32_t manager) {
    std::uint32_t node = runtime.memory().load32(manager + 16u);
    const std::uint32_t sentinel = manager + 16u;
    for (int index = 0; index < 8 && node != 0u &&
                        node != sentinel; ++index) {
        if (!runtime.memory().contains(node, 12u)) break;
        const std::uint32_t name =
            runtime.memory().load32(node + 8u);
        std::string node_name;
        if (name != 0u && runtime.memory().contains(name, 1u)) {
            node_name = runtime.memory().read_c_string(name, 64u);
        }
        std::cerr << "[tow2-arc] node=" << psprecomp::hex32(node)
                  << " name=\"" << node_name << "\"";
        if (node_name == "title/title.arc" &&
            runtime.memory().contains(name + 264u, 4u)) {
            const std::uint32_t source =
                runtime.memory().load32(name + 264u);
            std::cerr << " src=" << psprecomp::hex32(source);
            if (source != 0u &&
                runtime.memory().contains(source, 40u)) {
                for (std::uint32_t k = 0; k < 10u; ++k) {
                    std::cerr << " "
                              << psprecomp::hex32(
                                     runtime.memory().load32(
                                         source + k * 4u));
                }
            }
        }
        std::cerr << "\n";
        node = runtime.memory().load32(node);
    }
}

void DiagnosticsFeature::inspect_open_archive(psprecomp::Runtime &runtime,
                                        const std::string &path) {
    std::error_code error;
    std::filesystem::path host = runtime.translate_path(path);
    if (!std::filesystem::is_regular_file(host, error)) {
        host = runtime.game_root() / "PSP_GAME" / "USRDIR" / path;
    }
    if (std::filesystem::is_regular_file(host, error)) {
        if (inspect_archive_ != nullptr) inspect_archive_(host, path);
    }
}

void DiagnosticsFeature::trace_scene_caller_pcs(
    const psprecomp::AllegrexContext &ctx,
    std::uint32_t dispatch_pc,
    std::int32_t thread_uid) {
    if (dispatch_pc != 0x08817298u && dispatch_pc != 0x08813874u &&
        dispatch_pc != 0x08814460u && dispatch_pc != 0x0881460Cu &&
        dispatch_pc != 0x08813F00u) {
        return;
    }
    if (scene_caller_logged_ >= 40u) return;
    ++scene_caller_logged_;
    std::cerr << "[tow2-scene-caller] pc="
              << psprecomp::hex32(dispatch_pc)
              << " ra=" << psprecomp::hex32(ctx.gpr[31])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " a1=" << psprecomp::hex32(ctx.gpr[5])
              << " uid=" << thread_uid << "\n";
}

void DiagnosticsFeature::run_container_diagnostics(
    psprecomp::Runtime &runtime,
    const psprecomp::AllegrexContext &ctx) {
    if (!tow2::env_present("PSPRECOMP_TOW2_DRIVE_CONTAINER")) return;
    if (drive_container_countdown_ > 0) {
        --drive_container_countdown_;
        return;
    }
    if (drive_container_countdown_ != 0) return;
    drive_container_countdown_ = -1;
    constexpr std::uint32_t kVtable = 0x08C44B08u;
    for (std::uint32_t address = 0x08D15000u; address < 0x08EC7000u;
         address += 4u) {
        if (!runtime.memory().contains(address, 4u)) continue;
        if (runtime.memory().load32(address) == kVtable) {
            watched_container_ = address;
            break;
        }
    }
    std::cerr << "[tow2-state] container="
              << psprecomp::hex32(watched_container_)
              << " state="
              << psprecomp::hex32(
                     watched_container_ != 0u
                         ? runtime.memory().load32(
                               watched_container_ + 1228u)
                         : 0u)
              << "\n";
    if (tow2::env_present("PSPRECOMP_TOW2_RESOLVE")) {
        const char *query = tow2::env_value("PSPRECOMP_TOW2_RESOLVE");
        run_resolver_probe(runtime, ctx, query);
    }
    if (tow2::env_present("PSPRECOMP_TOW2_VFS_CHECK")) {
        run_vfs_check(runtime, ctx);
    }
}

void DiagnosticsFeature::run_resolver_probe(psprecomp::Runtime &runtime,
                                      const psprecomp::AllegrexContext &ctx,
                                      const char *query) {
    write_resolver_query(runtime, query);
    psprecomp::AllegrexContext manager_ctx = ctx;
    manager_ctx.set_gpr(4, 0u);
    manager_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
    const bool manager_ok = run_isolated_aot(
        runtime, manager_ctx, 0x08AC5338u, kIsolatedReturnSentinel,
        200000, "resolve-manager");
    const std::uint32_t manager = manager_ctx.gpr[2];
    psprecomp::AllegrexContext resolve_ctx = ctx;
    resolve_ctx.set_gpr(4, manager);
    resolve_ctx.set_gpr(5, kResolverQueryBuffer);
    resolve_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
    const bool resolve_ok = run_isolated_aot(
        runtime, resolve_ctx, 0x08A58D3Cu, kIsolatedReturnSentinel,
        500000, "resolve");
    std::cerr << "[tow2-resolve] query=\"" << query
              << "\" manager_ok=" << (manager_ok ? 1 : 0)
              << " manager=" << psprecomp::hex32(manager)
              << " ok=" << (resolve_ok ? 1 : 0)
              << " ret=" << psprecomp::hex32(resolve_ctx.gpr[2])
              << "\n";
    dump_resolver_manager(runtime, manager);
}

void DiagnosticsFeature::write_resolver_query(psprecomp::Runtime &runtime,
                                        const char *query) {
    if (!runtime.memory().contains(kResolverQueryBuffer, 128u)) return;
    for (std::size_t i = 0; i < 128u; ++i) {
        runtime.memory().store8(
            kResolverQueryBuffer + static_cast<std::uint32_t>(i), 0u);
    }
    for (std::size_t i = 0; query[i] != '\0' && i < 127u; ++i) {
        runtime.memory().store8(
            kResolverQueryBuffer + static_cast<std::uint32_t>(i),
            static_cast<std::uint8_t>(query[i]));
    }
}

void DiagnosticsFeature::dump_resolver_manager(psprecomp::Runtime &runtime,
                                         std::uint32_t manager) {
    if (manager == 0u ||
        !runtime.memory().contains(manager + 16u, 8u)) {
        return;
    }
    const std::uint32_t head =
        runtime.memory().load32(manager + 16u);
    std::cerr << "[tow2-resolve] head="
              << psprecomp::hex32(head)
              << " sentinel=" << psprecomp::hex32(manager + 16u);
    if (head != manager + 16u &&
        runtime.memory().contains(head + 8u, 4u)) {
        const std::uint32_t name =
            runtime.memory().load32(head + 8u);
        std::cerr << " name=" << psprecomp::hex32(name)
                  << " \""
                  << (runtime.memory().contains(name, 1u)
                          ? runtime.memory().read_c_string(name, 64u)
                          : std::string())
                  << "\"";
        if (runtime.memory().contains(name + 264u, 4u)) {
            const std::uint32_t source =
                runtime.memory().load32(name + 264u);
            std::cerr << " src=" << psprecomp::hex32(source);
            if (source != 0u &&
                runtime.memory().contains(source, 4u)) {
                const std::uint32_t svtable =
                    runtime.memory().load32(source);
                std::cerr << " svt="
                          << psprecomp::hex32(svtable);
                if (runtime.memory().contains(svtable + 36u, 4u)) {
                    std::cerr << " open="
                              << psprecomp::hex32(
                                     runtime.memory().load32(
                                         svtable + 36u));
                }
                for (std::uint32_t index = 0; index < 12u;
                     ++index) {
                    std::cerr << " svt+" << index * 4u << "="
                              << psprecomp::hex32(
                                     runtime.memory().load32(
                                         svtable + index * 4u));
                }
            }
        }
    }
    std::cerr << "\n";
}

DiagnosticsFeature::VfsProbeResult DiagnosticsFeature::probe_vfs_entry(
    psprecomp::Runtime &runtime,
    const psprecomp::AllegrexContext &ctx) {
    VfsProbeResult result;
    psprecomp::AllegrexContext manager_ctx = ctx;
    manager_ctx.set_gpr(4, 0u);
    manager_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
    result.manager_ok = run_isolated_aot(
        runtime, manager_ctx, 0x08AC5338u, kIsolatedReturnSentinel,
        200000, "vfs-manager");
    result.manager = manager_ctx.gpr[2];
    psprecomp::AllegrexContext find_ctx = ctx;
    find_ctx.set_gpr(4, result.manager);
    find_ctx.set_gpr(5, 0x08C239A4u); // "TitleArchive/water_02.ppt"
    find_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
    result.find_ok = run_isolated_aot(
        runtime, find_ctx, 0x08A59378u, kIsolatedReturnSentinel,
        200000, "vfs-find");
    result.find = find_ctx.gpr[2];
    return result;
}

void DiagnosticsFeature::run_vfs_check(psprecomp::Runtime &runtime,
                                 const psprecomp::AllegrexContext &ctx) {
    const VfsProbeResult probe = probe_vfs_entry(runtime, ctx);
    std::cerr << "[tow2-vfs-check] manager_ok="
              << (probe.manager_ok ? 1 : 0) << " manager="
              << psprecomp::hex32(probe.manager) << " find_ok="
              << (probe.find_ok ? 1 : 0) << " find="
              << psprecomp::hex32(probe.find) << "\n";
    dump_vfs_list(runtime, probe.manager);
}

void DiagnosticsFeature::dump_vfs_list(psprecomp::Runtime &runtime,
                                 std::uint32_t manager) {
    if (manager == 0u ||
        !runtime.memory().contains(manager + 16u, 12u)) {
        return;
    }
    std::cerr << "[tow2-vfs-check] head="
              << psprecomp::hex32(
                     runtime.memory().load32(manager + 16u))
              << " sentinel=" << psprecomp::hex32(manager + 16u)
              << " +20="
              << psprecomp::hex32(
                     runtime.memory().load32(manager + 20u))
              << " +24="
              << psprecomp::hex32(
                     runtime.memory().load32(manager + 24u))
              << "\n";
    std::uint32_t node =
        runtime.memory().load32(manager + 16u);
    for (int index = 0; index < 16 && node != 0u &&
                        node != manager + 16u; ++index) {
        if (!runtime.memory().contains(node, 16u)) break;
        const std::uint32_t name =
            runtime.memory().load32(node + 8u);
        std::string text;
        if (name != 0u &&
            runtime.memory().contains(name, 1u)) {
            text = runtime.memory().read_c_string(name, 64u);
        }
        std::cerr << "[tow2-vfs-check] node="
                  << psprecomp::hex32(node) << " next="
                  << psprecomp::hex32(
                         runtime.memory().load32(node))
                  << " name=" << psprecomp::hex32(name)
                  << " \"" << text << "\"\n";
        if (index == 0) {
            dump_vfs_node(runtime, node);
            dump_container_sprites(runtime);
            dump_mount_child_objects(runtime, node);
        }
        node = runtime.memory().load32(node);
    }
}

void DiagnosticsFeature::dump_vfs_node(psprecomp::Runtime &runtime,
                                 std::uint32_t node) {
    for (std::uint32_t offset = 0; offset < 0x110u;
         offset += 4u) {
        if (!runtime.memory().contains(node + offset, 4u))
            break;
        const std::uint32_t word =
            runtime.memory().load32(node + offset);
        if (word == 0u) continue;
        std::cerr << "[tow2-vfs-check]   +" << offset
                  << " = " << psprecomp::hex32(word);
        if (word >= 0x08C00000u && word < 0x08D20000u &&
            runtime.memory().contains(word, 1u)) {
            const std::string s =
                runtime.memory().read_c_string(word, 48u);
            bool printable = !s.empty();
            for (char c : s) {
                if (c < 0x20 || c > 0x7E) printable = false;
            }
            if (printable) std::cerr << " \"" << s << "\"";
        }
        std::cerr << "\n";
    }
}

void DiagnosticsFeature::dump_container_sprites(psprecomp::Runtime &runtime) {
    for (std::uint32_t sprite = 0; sprite < 5u; ++sprite) {
        const std::uint32_t base =
            watched_container_ + 576u + sprite * 128u;
        std::cerr << "[tow2-sprite] " << sprite << " @"
                  << psprecomp::hex32(base) << ":";
        for (std::uint32_t offset = 0; offset < 128u;
             offset += 4u) {
            std::cerr << " "
                      << psprecomp::hex32(
                             runtime.memory().load32(
                                 base + offset));
        }
        std::cerr << "\n";
        if (sprite == 0u) {
            const std::uint32_t vt =
                runtime.memory().load32(base);
            for (std::uint32_t index = 0; index < 20u;
                 ++index) {
                std::cerr << "[tow2-sprite] vt+"
                          << index * 4u << " = "
                          << psprecomp::hex32(
                                 runtime.memory().load32(
                                     vt + index * 4u))
                          << "\n";
            }
        }
    }
}

void DiagnosticsFeature::dump_mount_child_objects(psprecomp::Runtime &runtime,
                                            std::uint32_t node) {
    for (const std::uint32_t field : {64u, 68u}) {
        const std::uint32_t object =
            runtime.memory().load32(node + field);
        if (object == 0u ||
            !runtime.memory().contains(object, 4u))
            continue;
        std::cerr << "[tow2-mount] +" << field << " obj="
                  << psprecomp::hex32(object)
                  << " vtable="
                  << psprecomp::hex32(
                         runtime.memory().load32(object))
                  << "\n";
        for (std::uint32_t offset = 0; offset < 32u;
             offset += 4u) {
            std::cerr << "[tow2-mount]   obj+"
                      << offset << " = "
                      << psprecomp::hex32(
                             runtime.memory().load32(
                                 object + offset))
                      << "\n";
        }
        const std::uint32_t table =
            runtime.memory().load32(object);
        for (std::uint32_t index = 0; index < 12u;
             ++index) {
            std::cerr << "[tow2-mount]   vt+"
                      << index * 4u << " = "
                      << psprecomp::hex32(
                             runtime.memory().load32(
                                 table + index * 4u))
                      << "\n";
        }
    }
}

void DiagnosticsFeature::watch_container_state(psprecomp::Runtime &runtime,
                                         std::int32_t thread_uid) {
    if (!tow2::env_present("PSPRECOMP_TOW2_STATE_WATCH") ||
        watched_container_ == 0u ||
        !runtime.memory().contains(watched_container_ + 1228u, 8u)) {
        return;
    }
    const std::uint32_t state =
        runtime.memory().load32(watched_container_ + 1228u);
    if (state == last_container_state_) return;
    std::cerr << "[tow2-state] " << psprecomp::hex32(last_container_state_)
              << " -> " << psprecomp::hex32(state)
              << " after_pc=" << psprecomp::hex32(state_prev_pc_)
              << " uid=" << thread_uid << "\n";
    last_container_state_ = state;
}

void DiagnosticsFeature::scene_watch_hook(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx,
                                    std::uint32_t dispatch_pc,
                                    std::int32_t thread_uid) {
    if (dispatch_pc == 0x08A59C10u) {
        std::cerr << "[tow2-open-ret] v0=" << psprecomp::hex32(ctx.gpr[2])
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
    trace_return_value(ctx, dispatch_pc, thread_uid);
    watch_scene_pointer(runtime, dispatch_pc, thread_uid);
}

void DiagnosticsFeature::trace_return_value(const psprecomp::AllegrexContext &ctx,
                                      std::uint32_t dispatch_pc,
                                      std::int32_t thread_uid) {
    if (trace_ret_.empty() ||
        scheduler_.now_us() < trace_ret_from_us_) {
        return;
    }
    const std::uint32_t value = ctx.gpr[2];
    for (const std::uint32_t target : trace_ret_) {
        if (value != target) continue;
        if (trace_ret_logged_++ < 400u) {
            std::cerr << "[tow2-ret] pc=" << psprecomp::hex32(dispatch_pc)
                      << " uid=" << thread_uid
                      << " v0=" << psprecomp::hex32(value)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
        }
        break;
    }
}

void DiagnosticsFeature::watch_scene_pointer(psprecomp::Runtime &runtime,
                                       std::uint32_t dispatch_pc,
                                       std::int32_t thread_uid) {
    const std::uint32_t scene =
        runtime.memory().contains(0x08D14F2Cu, 4u)
            ? runtime.memory().load32(0x08D14F2Cu) : 0u;
    std::uint32_t value = 0xFFFFFFFFu;
    if (scene != 0u && runtime.memory().contains(scene + 4u, 2u)) {
        value = runtime.memory().load16(scene + 4u);
    }
    if (scene == scene_watch_address_ && value == scene_watch_value_) return;
    std::cerr << "[tow2-scene-watch] scene="
              << psprecomp::hex32(scene)
              << " value=" << psprecomp::hex32(value)
              << " dispatch=" << psprecomp::hex32(dispatch_pc)
              << " uid=" << thread_uid << "\n";
    scene_watch_address_ = scene;
    scene_watch_value_ = value;
}

// Pre-chained-call variant of TRACE_PCS: logs chained calls into the listed
// target PCs, with the caller's return address and arguments.
void DiagnosticsFeature::chained_call_pre_hook(psprecomp::Runtime &,
                                         psprecomp::AllegrexContext &ctx,
                                         std::uint32_t target_pc,
                                         std::uint32_t native_depth) {
    trace_chain_from(ctx, target_pc);
    trace_chained_pcs(ctx, target_pc, native_depth);
}

void DiagnosticsFeature::trace_chain_from(const psprecomp::AllegrexContext &ctx,
                                    std::uint32_t target_pc) {
    if (chain_from_end_ == 0u ||
        ctx.gpr[31] < chain_from_start_ ||
        ctx.gpr[31] >= chain_from_end_) {
        return;
    }
    if (chain_from_logged_++ < 600u) {
        std::cerr << "[tow2-chain-from] target="
                  << psprecomp::hex32(target_pc)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " t_us=" << scheduler_.now_us()
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " a1=" << psprecomp::hex32(ctx.gpr[5])
                  << " a2=" << psprecomp::hex32(ctx.gpr[6])
                  << " a3=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
    }
}

void DiagnosticsFeature::trace_chained_pcs(const psprecomp::AllegrexContext &ctx,
                                     std::uint32_t target_pc,
                                     std::uint32_t native_depth) {
    if (trace_pcs_.empty()) return;
    for (const std::uint32_t target : trace_pcs_) {
        if (target_pc != target) continue;
        if (chain_pc_logged_++ < 600u) {
            std::cerr << "[tow2-chain] pc=" << psprecomp::hex32(target_pc)
                      << " depth=" << native_depth
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
        }
        break;
    }
}

// Post-chained-call variant of TRACE_RET: catches getters reached through
// invoke_chained_call(), which the outer dispatch hooks do not observe.
void DiagnosticsFeature::chained_call_return_hook(psprecomp::Runtime &,
                                            psprecomp::AllegrexContext &ctx,
                                            std::uint32_t target_pc,
                                            std::uint32_t native_depth) {
    if (trace_ret_.empty() || scheduler_.now_us() < trace_ret_from_us_) return;
    const std::uint32_t value = ctx.gpr[2];
    for (const std::uint32_t target : trace_ret_) {
        if (value != target) continue;
        if (chain_ret_logged_++ < 400u) {
            std::cerr << "[tow2-chain-ret] pc=" << psprecomp::hex32(target_pc)
                      << " depth=" << native_depth
                      << " v0=" << psprecomp::hex32(value)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
        }
        break;
    }
}

void DiagnosticsFeature::run_startup_probes(psprecomp::Runtime &runtime,
                                           std::uint32_t user_arena_start) {
    if (tow2::env_present("PSPRECOMP_TOW2_SCAN_POINTERS")) {
        const std::array<std::uint32_t, 10> targets{
            0x088206D8u, 0x0896FEC4u, 0x08970A00u, 0x0881F5B0u, 0x08817298u,
            0x08813874u, 0x08814848u, 0x08817AD0u, 0x08814460u, 0x08818FB4u};
        for (std::uint32_t address = 0x08804000u;
             address + 4u <= user_arena_start; address += 4u) {
            if (!runtime.memory().contains(address, 4u)) continue;
            const std::uint32_t value = runtime.memory().load32(address);
            bool match = false;
            for (const std::uint32_t target : targets) {
                if (value == target) match = true;
            }
            if (!match) continue;
            std::cerr << "[tow2-ptr] " << psprecomp::hex32(value) << " at "
                      << psprecomp::hex32(address) << " words:";
            for (std::int32_t i = -4; i <= 4; ++i) {
                const std::uint32_t at = static_cast<std::uint32_t>(
                    static_cast<std::int32_t>(address) + i * 4);
                if (!runtime.memory().contains(at, 4u)) continue;
                std::cerr << " " << (i == 0 ? "*" : "")
                          << psprecomp::hex32(runtime.memory().load32(at));
            }
            std::cerr << "\n";
        }
        std::cerr << "[tow2-ptr] table 0x08C71E00..0x08C71F00:\n";
        for (std::uint32_t address = 0x08C71E00u; address < 0x08C71F00u;
             address += 0x10u) {
            std::cerr << "[tow2-ptr] " << psprecomp::hex32(address) << ":";
            for (std::uint32_t offset = 0; offset < 0x10u; offset += 4u) {
                std::cerr << " " << psprecomp::hex32(
                    runtime.memory().load32(address + offset));
            }
            std::cerr << "\n";
        }
    }
    if (const char *scan_text = tow2::env_value("PSPRECOMP_TOW2_SCAN_WORD");
        scan_text != nullptr && *scan_text != '\0') {
        std::vector<std::uint32_t> targets;
        const char *cursor = scan_text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor) break;
            targets.push_back(static_cast<std::uint32_t>(value));
            cursor = end;
        }
        for (std::uint32_t address = 0x08804000u;
             address + 4u <= user_arena_start; address += 4u) {
            if (!runtime.memory().contains(address, 4u)) continue;
            const std::uint32_t value = runtime.memory().load32(address);
            bool match = false;
            for (const std::uint32_t target : targets) {
                if (value == target) {
                    match = true;
                    break;
                }
            }
            if (!match) continue;
            std::cerr << "[tow2-word] " << psprecomp::hex32(value) << " at "
                      << psprecomp::hex32(address) << "\n";
        }
    }
}

void DiagnosticsFeature::report_threads() {
    const psprecomp::GuestMemory *movie_memory = intro_movie_.memory();
    std::cerr << "[tow2] thread states:\n";
    for (const auto &[uid, thread] : scheduler_.threads()) {
        std::cerr << "  uid=" << uid << " name=\"" << thread.name
                  << "\" state=" << Scheduler::thread_state_name(thread.state)
                  << " priority=" << thread.priority
                  << " pc=" << psprecomp::hex32(thread.context.pc)
                  << " sp=" << psprecomp::hex32(thread.context.gpr[29]) << "\n";
    }
    std::cerr << "[tow2] ready:";
    for (const Scheduler::ReadyEntry &entry : scheduler_.ready()) {
        std::cerr << " " << entry.uid;
    }
    std::cerr << "\n";
    if (movie_memory != nullptr &&
        movie_memory->contains(0x08D9B920u, 4u)) {
        const std::uint32_t manager = 0x08D9B920u;
        const std::uint32_t vtable = movie_memory->load32(manager);
        const std::uint32_t impl =
            movie_memory->contains(manager + 0x3BF4u, 4u)
                ? movie_memory->load32(manager + 0x3BF4u) : 0u;
        const std::uint32_t id =
            movie_memory->contains(manager + 0x3BF0u, 2u)
                ? movie_memory->load16(manager + 0x3BF0u) : 0u;
        std::cerr << "[tow2] quest manager vtable="
                  << psprecomp::hex32(vtable)
                  << " scene_impl=" << psprecomp::hex32(impl)
                  << " scene_id=" << id
                  << " callback=" << psprecomp::hex32(
                         movie_memory->contains(manager + 0x3BF8u, 4u)
                             ? movie_memory->load32(manager + 0x3BF8u) : 0u)
                  << "\n";
        if (impl != 0u && movie_memory->contains(impl, 8u)) {
            std::cerr << "[tow2] scene vtable="
                      << psprecomp::hex32(movie_memory->load32(impl))
                      << " id=" << movie_memory->load32(impl + 4u) << "\n";
        }
    }
    if (asset_owner_ != 0u && movie_memory != nullptr) {
        const std::uint32_t container = asset_owner_ + 12032u;
        std::cerr << "[tow2] title owner=" << psprecomp::hex32(asset_owner_)
                  << " container=" << psprecomp::hex32(container);
        if (movie_memory->contains(container, 1236u)) {
            std::cerr << " vtable="
                      << psprecomp::hex32(movie_memory->load32(container))
                      << " frame=" << movie_memory->load32(container + 1228u)
                      << " anim=" << static_cast<unsigned>(
                             movie_memory->load8(container + 1232u));
        }
        std::cerr << "\n";
    }
    if (movie_memory != nullptr && movie_memory->contains(0x08D14F10u, 16u)) {
        const std::uint32_t manager = movie_memory->load32(0x08D14F10u);
        const std::uint32_t pump = movie_memory->load32(0x08D14F14u);
        const std::uint32_t fade = movie_memory->load32(0x08D14F18u);
        std::cerr << "[tow2] managers queue=" << psprecomp::hex32(manager)
                  << " pump=" << psprecomp::hex32(pump)
                  << " fade=" << psprecomp::hex32(fade);
        if (manager != 0u &&
            movie_memory->contains(manager + 520u, 0x30u)) {
            const std::uint32_t queue = manager + 520u;
            std::cerr << " queue_head="
                      << psprecomp::hex32(movie_memory->load32(queue + 0x24u))
                      << " queue_tail="
                      << psprecomp::hex32(movie_memory->load32(queue + 0x28u));
        }
        std::cerr << "\n";
    }
    if (movie_memory != nullptr &&
        tow2::env_present("PSPRECOMP_TOW2_VFS_DUMP")) {
        for (const std::uint32_t base : {0x08D4F0C0u, 0x08D4F120u}) {
            if (!movie_memory->contains(base, 0x260u)) continue;
            std::cerr << "[tow2-vfs] base=" << psprecomp::hex32(base)
                      << " head=" << psprecomp::hex32(movie_memory->load32(base))
                      << " sentinel=" << psprecomp::hex32(base + 4u)
                      << " sema="
                      << psprecomp::hex32(movie_memory->load32(base + 56u))
                      << " lock="
                      << psprecomp::hex32(movie_memory->load32(base + 576u))
                      << "\n";
        }
    }
    if (movie_memory != nullptr &&
        tow2::env_present("PSPRECOMP_TOW2_TITLE_VTABLE") &&
        title_screen_.title_object() != 0u &&
        movie_memory->contains(title_screen_.title_object() + 12036u, 4u)) {
        const std::uint32_t container = title_screen_.title_object() + 12032u;
        const std::uint32_t vtable = movie_memory->load32(container);
        std::cerr << "[tow2-vt] final container=" << psprecomp::hex32(container)
                  << " vtable=" << psprecomp::hex32(vtable)
                  << " state="
                  << psprecomp::hex32(movie_memory->load32(container + 1228u))
                  << "\n";
        for (std::uint32_t index = 0;
             index < 32u && vtable != 0u &&
             movie_memory->contains(vtable + index * 4u, 4u); ++index) {
            std::cerr << "[tow2-vt] +" << index * 4u << " = "
                      << psprecomp::hex32(
                             movie_memory->load32(vtable + index * 4u))
                      << "\n";
        }
    }
    if (movie_memory != nullptr &&
        tow2::env_present("PSPRECOMP_TOW2_TITLE_VTABLE") &&
        asset_owner_ != 0u) {
        const std::uint32_t owner = asset_owner_;
        const std::uint32_t container = owner + 12032u;
        std::cerr << "[tow2-owner] owner=" << psprecomp::hex32(owner)
                  << " vtable=" << psprecomp::hex32(
                         movie_memory->load32(owner))
                  << "\n";
        if (movie_memory->contains(container, 1300u)) {
            const std::uint32_t cvtable = movie_memory->load32(container);
            std::cerr << "[tow2-owner] container="
                      << psprecomp::hex32(container)
                      << " vtable=" << psprecomp::hex32(cvtable)
                      << " state="
                      << psprecomp::hex32(
                             movie_memory->load32(container + 1228u))
                      << " b1232="
                      << static_cast<unsigned>(
                             movie_memory->load8(container + 1232u))
                      << " b1233="
                      << static_cast<unsigned>(
                             movie_memory->load8(container + 1233u))
                      << " p560="
                      << psprecomp::hex32(
                             movie_memory->load32(container + 560u))
                      << " p568="
                      << psprecomp::hex32(
                             movie_memory->load32(container + 568u))
                      << "\n";
            for (std::uint32_t index = 0;
                 index < 24u && cvtable != 0u &&
                 movie_memory->contains(cvtable + index * 4u, 4u); ++index) {
                std::cerr << "[tow2-owner] +" << index * 4u << " = "
                          << psprecomp::hex32(
                                 movie_memory->load32(cvtable + index * 4u))
                          << "\n";
            }
        }
    }
    if (movie_memory != nullptr &&
        tow2::env_present("PSPRECOMP_TOW2_FIND_CONTAINER")) {
        constexpr std::uint32_t kAssetContainerVtable = 0x08C44B08u;
        for (std::uint32_t address = 0x08D15000u; address < 0x0A000000u;
             address += 4u) {
            if (!movie_memory->contains(address, 4u)) continue;
            if (movie_memory->load32(address) != kAssetContainerVtable) continue;
            const std::uint32_t container = address;
            const std::uint32_t owner = address - 12032u;
            std::cerr << "[tow2-container] at=" << psprecomp::hex32(container)
                      << " owner=" << psprecomp::hex32(owner)
                      << " state="
                      << psprecomp::hex32(
                             movie_memory->load32(container + 1228u))
                      << " b1232="
                      << static_cast<unsigned>(
                             movie_memory->load8(container + 1232u))
                      << " b1233="
                      << static_cast<unsigned>(
                             movie_memory->load8(container + 1233u))
                      << " p1224="
                      << psprecomp::hex32(
                             movie_memory->load32(container + 1224u))
                      << "\n";
            for (std::uint32_t index = 0; index < 32u; ++index) {
                std::cerr << "[tow2-container] +" << index * 4u << " = "
                          << psprecomp::hex32(movie_memory->load32(
                                 kAssetContainerVtable + index * 4u))
                          << "\n";
            }
            break;
        }
    }
    if (movie_memory != nullptr &&
        tow2::env_present("PSPRECOMP_TOW2_PPT_SCAN")) {
        struct Pattern {
            const char *name;
            std::uint32_t word0;
            std::uint32_t word1;
        };
        const Pattern patterns[] = {
            {"sky.ppt", 0x00747070u, 0x02000200u},
            {"titlelogo.ppt", 0x00747070u, 0x00800200u},
            {"bird.ppt", 0x00747070u, 0x00800100u},
            {"title.eai", 0x00494145u, 0x00000000u},
        };
        for (const Pattern &pattern : patterns) {
            int hits = 0;
            for (std::uint32_t address = 0x08800000u; address < 0x0A000000u;
                 address += 4u) {
                if (!movie_memory->contains(address + 8u, 8u)) break;
                if (movie_memory->load32(address) != pattern.word0) continue;
                if (movie_memory->load32(address + 4u) != pattern.word1) continue;
                std::cerr << "[tow2-ppt] found " << pattern.name << " at "
                          << psprecomp::hex32(address) << "\n";
                if (++hits >= 6) break;
            }
            if (hits == 0) {
                std::cerr << "[tow2-ppt] no " << pattern.name
                          << " in guest memory\n";
            }
        }
    }
    kernel_objects_.report_state();
    intro_movie_.report_state();
}

// Diagnostic guard for the game's free() (0x08A7680C), which is the generated
// unit 313 entry 69. A block whose header pointer at block+0 is zero has never
// been linked into the allocator (the first block of a heap region that was not
// initialised), and the real free() dereferences it immediately. With
// PSPRECOMP_TOW2_SKIP_INVALID_FREE=1 the guard leaks that block instead of
// faulting so the caller can be traced further.
void DiagnosticsFeature::free_guard(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t pointer = ctx.gpr[4];
    const bool header_ok =
        pointer != 0u && runtime.memory().contains(pointer - 64u, 8u);
    const bool invalid = header_ok && runtime.memory().load32(pointer - 64u) == 0u;
    if (skip_invalid_free_ && invalid) {
        if (invalid_free_skipped_++ < 16u) {
            std::cerr << "[tow2-heap] skip invalid free("
                      << psprecomp::hex32(pointer) << ") block="
                      << psprecomp::hex32(pointer - 64u)
                      << " (header next=0)\n";
        }
        if (invalid_free_skipped_ == 1u && runtime.memory().contains(0x08D0460Cu, 4u)) {
            const std::uint32_t heap =
                runtime.memory().load32(0x08D0460Cu);
            const std::uint32_t region =
                (heap != 0u && runtime.memory().contains(heap + 8u, 4u))
                    ? runtime.memory().load32(heap + 8u) : 0u;
            std::cerr << "[tow2-heap] heap=" << psprecomp::hex32(heap)
                      << " region=" << psprecomp::hex32(region) << "\n";
            if (region != 0u && runtime.memory().contains(region, 0x20u)) {
                std::cerr << "[tow2-heap] region head:";
                for (std::uint32_t i = 0; i < 6u; ++i) {
                    std::cerr << " " << psprecomp::hex32(
                        runtime.memory().load32(region + i * 4u));
                }
                std::cerr << "\n";
            }
            for (std::uint32_t address = pointer - 0x80u;
                 address < pointer + 0x40u; address += 0x10u) {
                if (!runtime.memory().contains(address, 0x10u)) continue;
                std::cerr << "[tow2-heap] " << psprecomp::hex32(address) << ": "
                          << psprecomp::hex32(runtime.memory().load32(address))
                          << " " << psprecomp::hex32(runtime.memory().load32(address + 4u))
                          << " " << psprecomp::hex32(runtime.memory().load32(address + 8u))
                          << " " << psprecomp::hex32(runtime.memory().load32(address + 12u))
                          << "\n";
            }
        }
        ctx.set_gpr(2, 0u);
        return;
    }
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0313_entry(runtime, ctx, 69u, view);
}

void asset_start_trace(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx) {
    static int logged = 0;
    const std::uint32_t self = ctx.gpr[4];
    if (logged < 8 && runtime.memory().contains(self, 4u)) {
        const std::uint32_t vtable = runtime.memory().load32(self);
        const std::uint32_t hook =
            runtime.memory().contains(vtable + 180u, 4u)
                ? runtime.memory().load32(vtable + 180u) : 0u;
        std::cerr << "[tow2-asset] self=" << psprecomp::hex32(self)
                  << " vtable=" << psprecomp::hex32(vtable)
                  << " hook=" << psprecomp::hex32(hook)
                  << " a1=" << psprecomp::hex32(ctx.gpr[5])
                  << " a2=" << psprecomp::hex32(ctx.gpr[6])
                  << " a3=" << psprecomp::hex32(ctx.gpr[7])
                  << " a4=" << psprecomp::hex32(ctx.gpr[8]) << "\n";
        ++logged;
    }
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0301_entry(runtime, ctx, 372u, view);
}

void DiagnosticsFeature::asset_start_trace(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t self = ctx.gpr[4];
    if (asset_start_logged_ < 8 && runtime.memory().contains(self, 4u)) {
        const std::uint32_t vtable = runtime.memory().load32(self);
        const std::uint32_t hook =
            runtime.memory().contains(vtable + 180u, 4u)
                ? runtime.memory().load32(vtable + 180u) : 0u;
        std::cerr << "[tow2-asset] self=" << psprecomp::hex32(self)
                  << " vtable=" << psprecomp::hex32(vtable)
                  << " hook=" << psprecomp::hex32(hook)
                  << " a1=" << psprecomp::hex32(ctx.gpr[5])
                  << " a2=" << psprecomp::hex32(ctx.gpr[6])
                  << " a3=" << psprecomp::hex32(ctx.gpr[7])
                  << " a4=" << psprecomp::hex32(ctx.gpr[8]) << "\n";
        ++asset_start_logged_;
    }
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0301_entry(runtime, ctx, 372u, view);
}

// Snapshot a guest region at one guest time and print the 32-bit words that
// changed by a later guest time. Used to locate the class-grid selection
// fields without relying on a matching Ghidra build.
//   PSPRECOMP_TOW2_MEM_DIFF="mem_diff_start_us_:mem_diff_end_us_[:mem_diff_address_[:mem_diff_length_]]"
// Defaults: mem_diff_address_ 0x08D00000, mem_diff_length_ 0x00300000 (3 MiB).
void DiagnosticsFeature::mem_diff_present(psprecomp::Runtime &runtime) {

    if (!mem_diff_parsed_) {
        mem_diff_parsed_ = true;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_MEM_DIFF");
        if (text != nullptr && *text != '\0') {
            unsigned long long start = 0u;
            unsigned long long end = 0u;
            unsigned int addr = 0u;
            unsigned int len = 0u;
            const int fields = std::sscanf(text, "%llu:%llu:%i:%i",
                                           &start, &end, &addr, &len);
            if (fields >= 2) {
                mem_diff_start_us_ = start;
                mem_diff_end_us_ = end;
                if (fields >= 3 && addr != 0u) mem_diff_address_ = addr;
                if (fields >= 4 && len != 0u) mem_diff_length_ = len;
                mem_diff_enabled_ = mem_diff_end_us_ > mem_diff_start_us_ && (mem_diff_length_ & 3u) == 0u;
            }
            if (!mem_diff_enabled_) {
                std::cerr << "[tow2-memdiff] ignored config \"" << text
                          << "\"\n";
            }
        }
    }
    if (!mem_diff_enabled_ || mem_diff_done_) return;

    if (mem_diff_snapshot_.empty()) {
        if (scheduler_.now_us() < mem_diff_start_us_) return;
        if (!runtime.memory().contains(mem_diff_address_, mem_diff_length_)) {
            std::cerr << "[tow2-memdiff] range " << psprecomp::hex32(mem_diff_address_)
                      << "+" << mem_diff_length_ << " not mapped\n";
            mem_diff_done_ = true;
            return;
        }
        mem_diff_snapshot_.resize(mem_diff_length_);
        runtime.memory().copy_out(
            mem_diff_address_, std::span<std::uint8_t>(mem_diff_snapshot_.data(), mem_diff_snapshot_.size()));
        std::cerr << "[tow2-memdiff] mem_diff_snapshot_ t_us=" << scheduler_.now_us()
                  << " frame=" << present_count_
                  << " addr=" << psprecomp::hex32(mem_diff_address_)
                  << " len=" << mem_diff_length_
                  << " pad=" << psprecomp::hex32(pad_input_.injected_pad_mask(scheduler_.now_us())) << "\n";
        return;
    }
    if (scheduler_.now_us() < mem_diff_end_us_) return;
    mem_diff_done_ = true;
    std::uint32_t changes = 0u;
    std::uint32_t logged = 0u;
    for (std::uint32_t offset = 0u; offset + 4u <= mem_diff_length_; offset += 4u) {
        std::uint32_t old_value = 0u;
        std::memcpy(&old_value, mem_diff_snapshot_.data() + offset, 4u);
        const std::uint32_t new_value =
            runtime.memory().load32(mem_diff_address_ + offset);
        if (old_value == new_value) continue;
        ++changes;
        if (logged < 400u) {
            std::cerr << "[tow2-memdiff] " << psprecomp::hex32(mem_diff_address_ + offset)
                      << " " << psprecomp::hex32(old_value)
                      << " -> " << psprecomp::hex32(new_value) << "\n";
            ++logged;
        }
    }
    std::cerr << "[tow2-memdiff] diff t_us=" << scheduler_.now_us()
              << " frame=" << present_count_
              << " changed_words=" << changes
              << " logged=" << logged
              << " pad=" << psprecomp::hex32(pad_input_.injected_pad_mask(scheduler_.now_us())) << "\n";
}

// Probe a guest input_state_global_ that holds the input-state pointer and log its cached
// button word at +0x20 when it changes.
//   PSPRECOMP_TOW2_INPUT_STATE=1        (default input_state_global_ 0x08B1F42C)
//   PSPRECOMP_TOW2_INPUT_STATE=0xADDR   (override the input_state_global_)
void DiagnosticsFeature::input_state_present(psprecomp::Runtime &runtime) {

    if (!input_state_parsed_) {
        input_state_parsed_ = true;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_INPUT_STATE");
        if (text != nullptr && *text != '\0') {
            input_state_enabled_ = true;
            input_state_global_ = 0x08B1F42Cu;
            if (std::strcmp(text, "1") != 0) {
                const unsigned long value = std::strtoul(text, nullptr, 0);
                if (value != 0u) input_state_global_ = static_cast<std::uint32_t>(value);
            }
        }
    }
    if (!input_state_enabled_ || !runtime.memory().contains(input_state_global_, 4u)) return;
    const std::uint32_t pointer = runtime.memory().load32(input_state_global_);
    if (pointer == 0u || !runtime.memory().contains(pointer + 0x20u, 4u)) {
        if (pointer != input_state_last_ptr_) {
            std::cerr << "[tow2-input] frame=" << present_count_
                      << " input_state_global_=" << psprecomp::hex32(input_state_global_)
                      << " ptr=" << psprecomp::hex32(pointer)
                      << " (invalid)\n";
            input_state_last_ptr_ = pointer;
        }
        return;
    }
    const std::uint32_t mask = runtime.memory().load32(pointer + 0x20u);
    if (mask != input_state_last_mask_ || pointer != input_state_last_ptr_) {
        std::cerr << "[tow2-input] frame=" << present_count_
                  << " t_us=" << scheduler_.now_us()
                  << " ptr=" << psprecomp::hex32(pointer)
                  << " mask=" << psprecomp::hex32(mask) << "\n";
        input_state_last_mask_ = mask;
        input_state_last_ptr_ = pointer;
    }
}

// Watch a comma-separated list of guest 32-bit words and log every change.
//   PSPRECOMP_TOW2_WATCH32="0x08D4F6D0,0x08DA1F44"
void DiagnosticsFeature::watch32_present(psprecomp::Runtime &runtime) {
    if (!watch32_parsed_) {
        watch32_parsed_ = true;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_WATCH32");
        if (text != nullptr && *text != '\0') {
            const char *cursor = text;
            while (*cursor != '\0') {
                while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                    ++cursor;
                if (*cursor == '\0') break;
                char *end = nullptr;
                const unsigned long value = std::strtoul(cursor, &end, 0);
                if (end == cursor) break;
                watch32_addresses_.push_back(static_cast<std::uint32_t>(value));
                watch32_last_.push_back(0xFFFFFFFFu);
                cursor = end;
            }
        }
    }
    for (std::size_t index = 0u; index < watch32_addresses_.size(); ++index) {
        const std::uint32_t address = watch32_addresses_[index];
        if (!runtime.memory().contains(address, 4u)) continue;
        const std::uint32_t value = runtime.memory().load32(address);
        if (value == watch32_last_[index]) continue;
        std::cerr << "[tow2-watch32] frame=" << present_count_
                  << " t_us=" << scheduler_.now_us()
                  << " " << psprecomp::hex32(address)
                  << " " << psprecomp::hex32(watch32_last_[index])
                  << " -> " << psprecomp::hex32(value) << "\n";
        watch32_last_[index] = value;
    }
}

// One-shot present-time scan for 32-bit values in guest RAM. Unlike the
// startup SCAN_WORD pass this runs after the menu objects exist.
//   PSPRECOMP_TOW2_SCAN_WORD_AT="0x08D4F6B0,0x08D4F6D0"
//   PSPRECOMP_TOW2_SCAN_WORD_AT_US=12000000   (optional trigger time)
void DiagnosticsFeature::scan_word_present(psprecomp::Runtime &runtime) {
    if (!scan_word_parsed_) {
        scan_word_parsed_ = true;
        if (const char *text = tow2::env_value("PSPRECOMP_TOW2_SCAN_WORD_AT");
            text != nullptr && *text != '\0') {
            const char *cursor = text;
            while (*cursor != '\0') {
                while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                    ++cursor;
                if (*cursor == '\0') break;
                char *end = nullptr;
                const unsigned long value = std::strtoul(cursor, &end, 0);
                if (end == cursor) break;
                scan_word_targets_.push_back(static_cast<std::uint32_t>(value));
                cursor = end;
            }
        }
        if (const char *at_text = tow2::env_value("PSPRECOMP_TOW2_SCAN_WORD_AT_US"))
            scan_word_at_us_ = std::strtoull(at_text, nullptr, 0);
        scan_word_done_ = scan_word_targets_.empty();
    }
    if (scan_word_done_ || scheduler_.now_us() < scan_word_at_us_) return;
    scan_word_done_ = true;
    std::uint32_t hits = 0u;
    for (std::uint32_t address = 0x08800000u; address + 4u < 0x0A000000u;
         address += 4u) {
        if (!runtime.memory().contains(address, 4u)) continue;
        const std::uint32_t value = runtime.memory().load32(address);
        bool match = false;
        for (const std::uint32_t target : scan_word_targets_) {
            if (value == target) {
                match = true;
                break;
            }
        }
        if (!match) continue;
        std::cerr << "[tow2-word] " << psprecomp::hex32(value) << " at "
                  << psprecomp::hex32(address) << " t_us="
                  << scheduler_.now_us() << "\n";
        ++hits;
    }
    std::cerr << "[tow2-word] scan scan_word_done_ hits=" << hits
              << " t_us=" << scheduler_.now_us() << "\n";
}

// One-shot hex dump of guest regions at a guest time. Semicolon-separated
// dump_specs_ share one run:
//   PSPRECOMP_TOW2_DUMP_AT="t_us:address:length[;t_us:address:length...]"
void DiagnosticsFeature::dump_at_present(psprecomp::Runtime &runtime) {
    if (!dump_parsed_) {
        dump_parsed_ = true;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_DUMP_AT");
        if (text != nullptr && *text != '\0') {
            const char *cursor = text;
            while (*cursor != '\0') {
                while (*cursor == ';' || *cursor == ' ' || *cursor == '\n')
                    ++cursor;
                if (*cursor == '\0') break;
                unsigned long long at = 0u;
                unsigned int addr = 0u;
                unsigned int len = 0u;
                int consumed = 0;
                if (std::sscanf(cursor, "%llu:%i:%i%n", &at, &addr, &len,
                                &consumed) >= 3 &&
                    len != 0u && consumed > 0) {
                    dump_specs_.push_back(DumpSpec{
                        at, addr, (len + 3u) & ~3u, false});
                    cursor += consumed;
                } else {
                    break;
                }
            }
        }
        dump_all_done_ = dump_specs_.empty();
    }
    if (dump_all_done_) return;
    bool pending = false;
    for (DumpSpec &spec : dump_specs_) {
        if (spec.done) continue;
        if (scheduler_.now_us() < spec.at_us) { pending = true; continue; }
        spec.done = true;
        const std::uint32_t address = spec.address;
        const std::uint32_t length = spec.length;
        if (!runtime.memory().contains(address, length)) {
            std::cerr << "[tow2-dump] range " << psprecomp::hex32(address)
                      << "+" << length << " not mapped\n";
            continue;
        }
        std::cerr << "[tow2-dump] " << psprecomp::hex32(address) << "+" << length
                  << " t_us=" << scheduler_.now_us() << "\n";
        for (std::uint32_t offset = 0u; offset < length; offset += 16u) {
            std::cerr << "[tow2-dump] " << psprecomp::hex32(address + offset) << ":";
            for (std::uint32_t word = 0u; word < 16u && offset + word < length;
                 word += 4u) {
                std::cerr << " "
                          << psprecomp::hex32(
                                 runtime.memory().load32(address + offset + word));
            }
            std::cerr << "\n";
        }
    }
    dump_all_done_ = !pending;
}

// Diagnostic for the SceLibsndp notify stub at 0x08AE9C38 (jump target of
// FUN_0026b348).  The stub is a no-op in the image; log the handle it receives
// so the real operation can be identified.
void DiagnosticsFeature::sndp_stub_trace(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t handle = ctx.gpr[4];
    const std::uint32_t value = ctx.gpr[5];
    std::uint32_t at_handle = 0u;
    if (handle != 0u && runtime.memory().contains(handle, 8u)) {
        at_handle = runtime.memory().load32(handle);
    }
    if (sndp_logs_++ < 96u) {
        std::cerr << "[tow2-sndp] stub ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " a0=" << psprecomp::hex32(handle)
                  << " [a0]=" << psprecomp::hex32(at_handle)
                  << " a1=" << psprecomp::hex32(value)
                  << " uid=" << scheduler_.current_uid()
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
    ctx.set_gpr(2, 0u);
}

} // namespace tow2::features::diagnostics
