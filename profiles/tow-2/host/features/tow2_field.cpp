// Field/scene models and tracing hooks for ToW2.
//
// The model code and tracing hooks were moved from tow2_hle.cpp without
// changing their behavioral contracts; see tow2_field.hpp for the guest memory
// map and environment switches.
#include "tow2_field.hpp"

#include "tow2_env.hpp"
#include "tow2_isolated_aot.hpp"

#include "psprecomp/common.hpp"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace tow2::features::field {
namespace {

// Sentinel `ra` for synchronous isolated guest calls (never a registered PC).
constexpr std::uint32_t kIsolatedReturnSentinel = 0xDEADBEEFu;

} // namespace

FieldFeature *FieldFeature::s_active_ = nullptr;

FieldFeature::FieldFeature(Scheduler &scheduler,
                           const std::uint64_t &present_count,
                           const title_screen::TitleScreenFeature &title_screen,
                           const character_creation::CharacterCreationFeature &character_creation)
    : scheduler_(scheduler),
      present_count_(present_count),
      title_screen_(title_screen),
      character_creation_(character_creation) {}

void FieldFeature::set_archive_inspector(ArchiveInspector inspector) {
    inspect_archive_ = inspector;
}

void FieldFeature::on_title_mount_started() {
    if (tow2::env_present("PSPRECOMP_TOW2_DRIVE_CONTAINER"))
        drive_container_countdown_ = 20000;
}

std::uint32_t FieldFeature::asset_owner() const {
    return asset_owner_;
}

void FieldFeature::on_frame(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx) {
    apply_field_control(runtime);
    if (tow2::env_present("PSPRECOMP_TOW2_SCENE_RESTORE")) {
        field_scenario_model(runtime, ctx);
    }
    if (tow2::env_present("PSPRECOMP_TOW2_ACTOR_APPEND")) {
        field_actor_append_model(runtime, ctx);
    }
}

void FieldFeature::apply_field_control(psprecomp::Runtime &runtime) {
    if (!tow2::env_present("PSPRECOMP_TOW2_FIELD_CONTROL")) return;
    auto &memory = runtime.memory();
    constexpr std::uint32_t kLeader = 0x09FA1100u;
    constexpr std::uint32_t kField = 0x09FA02F0u;
    if (memory.contains(kField + 4u, 4u) &&
        memory.contains(kLeader + 4468u, 4u)) {
        const std::uint32_t entities = memory.load32(kField + 4u);
        const std::uint32_t player =
            memory.contains(entities, 4u)
                ? memory.load32(entities) : 0u;
        const std::uint32_t trigger =
            memory.load32(kLeader + 4404u);
        if (player != 0u && trigger != 0xFFFFFFFFu) {
            // Retire the opening-event trigger.
            memory.store32(kLeader + 4404u, 0xFFFFFFFFu);
            memory.store32(kLeader + 4408u, 0u);
            if (retired_field_triggers_++ < 8u) {
                std::cerr << "[tow2-field] retire trigger="
                          << psprecomp::hex32(trigger)
                          << " frame=" << present_count_
                          << " t_us=" << scheduler_.now_us() << "\n";
            }
        }
        // Model the scenario's actor spawn. The actor getter
        // (0x08A0F9C4) reads the pointer array at scene+4 and the
        // count at scene+8; the actor update (0x08A10A3C) walks
        // the field actor list at field+0x0C and drives the
        // controller at scene+708+id*32. Entity 0 is the player.
        constexpr std::uint32_t kScene = 0x08D9B920u;
        constexpr std::uint32_t kController = kScene + 708u;
        if (player != 0u && memory.contains(kController, 0x20u)) {
            memory.store32(kScene + 4u, entities);
            memory.store32(kScene + 8u, 1u);
            memory.store32(kController + 0u, player);
            memory.store8(kController + 1u, 0u);
            memory.store16(kController + 2u, 0u);
            memory.store8(kController + 28u, 1u);
            memory.store8(kField + 0x0Cu, 0u);
            memory.store8(kField + 0x0Du, 0xFFu);
            // Player-control movement list: 0x08DA0880+0xE4 is
            // walked by 0x0882F650 and drives each actor through
            // its vtable +68. The charmake confirm allocates the
            // 25520-byte character object; use it as the movement
            // actor once captured.
            constexpr std::uint32_t kListBuffer = 0x09F80000u;
            if (character_creation_.character_object() != 0u &&
                memory.contains(kListBuffer, 4u) &&
                memory.contains(character_creation_.character_object() + 0xA0u, 4u)) {
                memory.store32(kListBuffer, character_creation_.character_object());
                memory.store32(0x08DA0964u, kListBuffer);
                memory.store32(character_creation_.character_object() + 0xA0u, 0x80u);
            } else {
                memory.store32(0x08DA0964u, 0x08F37000u);
                memory.store32(player + 0xA0u, 0x80u);
            }
            // The game itself installs the correct camera target
            // node after the skit (0x08DA1E40), then clears it
            // because the scenario is missing. Capture the last
            // non-synthetic target and restore it once the skit
            // controller has finished (state -1). The node's
            // +0x08 actor list points at the player scene model.
            const std::uint32_t currentTarget =
                memory.load32(kLeader + 4468u);
            if (currentTarget != 0u &&
                currentTarget != 0x08DBC900u) {
                captured_target_ = currentTarget;
            }
            const std::uint32_t skitState =
                memory.contains(0x08DA0350u, 4u)
                    ? memory.load32(0x08DA0350u) : 0u;
            if (skitState == 0xFFFFFFFFu) {
                // 0x08A3AA98 expects the target-list node
                // (0x08DA1DD0), not the leader target node
                // (0x08DA1E40, which it would treat as a list
                // with count 0).
                memory.store8(kLeader + 4433u, 0x0Du);
                memory.store32(kLeader + 4468u, 0x08DA1DD0u);
            }
        }
    }
}

void FieldFeature::register_hooks() {
    s_active_ = this;
    if (tow2::env_present("PSPRECOMP_TOW2_SCENE_WATCH") ||
        tow2::env_present("PSPRECOMP_TOW2_SCENE_TRACE") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_PCS") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_RET") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_UID") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_RA") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_A0")) {
        psprecomp::set_runtime_pre_dispatch_hook(&FieldFeature::scene_caller_entry);
        if (tow2::env_present("PSPRECOMP_TOW2_SCENE_WATCH") ||
            tow2::env_present("PSPRECOMP_TOW2_SCENE_TRACE") ||
            tow2::env_present("PSPRECOMP_TOW2_TRACE_RET"))
            psprecomp::set_runtime_post_dispatch_hook(&FieldFeature::scene_watch_entry);
    }
    if (tow2::env_present("PSPRECOMP_TOW2_TRACE_RET"))
        psprecomp::set_runtime_post_chained_call_hook(&FieldFeature::chained_return_entry);
    if (tow2::env_present("PSPRECOMP_TOW2_TRACE_PCS") ||
        tow2::env_present("PSPRECOMP_TOW2_TRACE_CHAIN_FROM"))
        psprecomp::set_runtime_pre_chained_call_hook(&FieldFeature::chained_pre_entry);
}

// Raw hook trampolines: forward the runtime hook calls to the active feature.
void FieldFeature::scene_caller_entry(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx,
                                      std::uint32_t dispatch_pc,
                                      std::int32_t thread_uid) {
    if (s_active_ != nullptr)
        s_active_->scene_caller_hook(runtime, ctx, dispatch_pc, thread_uid);
}

void FieldFeature::scene_watch_entry(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx,
                                     std::uint32_t dispatch_pc,
                                     std::int32_t thread_uid) {
    if (s_active_ != nullptr)
        s_active_->scene_watch_hook(runtime, ctx, dispatch_pc, thread_uid);
}

void FieldFeature::chained_pre_entry(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx,
                                     std::uint32_t target_pc,
                                     std::uint32_t native_depth) {
    if (s_active_ != nullptr)
        s_active_->chained_call_pre_hook(runtime, ctx, target_pc, native_depth);
}

void FieldFeature::chained_return_entry(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx,
                                        std::uint32_t target_pc,
                                        std::uint32_t native_depth) {
    if (s_active_ != nullptr)
        s_active_->chained_call_return_hook(runtime, ctx, target_pc, native_depth);
}

void FieldFeature::scene_caller_hook(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx,
                       std::uint32_t dispatch_pc,
                       std::int32_t thread_uid) {
    static const std::vector<std::uint32_t> trace_pcs = [] {
        std::vector<std::uint32_t> targets;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_PCS");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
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
        return targets;
    }();
    static const std::uint64_t trace_pcs_from_us = [] {
        if (const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_PCS_FROM_US"))
            return static_cast<std::uint64_t>(std::strtoull(text, nullptr, 0));
        return std::uint64_t{0u};
    }();
    if (!trace_pcs.empty()) {
        for (const std::uint32_t target : trace_pcs) {
            if (dispatch_pc != target) continue;
            static std::uint64_t logged = 0u;
            if (scheduler_.now_us() >= trace_pcs_from_us && logged++ < 2000u) {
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
    static const std::vector<std::uint32_t> trace_ras = [] {
        std::vector<std::uint32_t> targets;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_RA");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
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
        return targets;
    }();
    if (!trace_ras.empty()) {
        for (const std::uint32_t target : trace_ras) {
            if (ctx.gpr[31] != target) continue;
            static std::uint64_t logged = 0u;
            if (logged++ < 400u) {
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
    static const std::vector<std::uint32_t> trace_a0s = [] {
        std::vector<std::uint32_t> targets;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_A0");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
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
        return targets;
    }();
    if (!trace_a0s.empty()) {
        for (const std::uint32_t target : trace_a0s) {
            if (ctx.gpr[4] != target) continue;
            struct A0Site {
                std::uint32_t pc;
                std::uint32_t ra;
                std::uint64_t count;
            };
            static std::vector<A0Site> sites;
            static bool summary_installed = false;
            if (!summary_installed) {
                summary_installed = true;
                std::atexit([] {
                    std::cerr << "[tow2-a0] summary sites=" << sites.size() << "\n";
                    for (const A0Site &site : sites) {
                        std::cerr << "[tow2-a0]   pc=" << psprecomp::hex32(site.pc)
                                  << " ra=" << psprecomp::hex32(site.ra)
                                  << " calls=" << site.count << "\n";
                    }
                });
            }
            A0Site *site = nullptr;
            for (A0Site &candidate : sites) {
                if (candidate.pc == dispatch_pc) { site = &candidate; break; }
            }
            if (site == nullptr) {
                sites.push_back(A0Site{dispatch_pc, ctx.gpr[31], 0u});
                site = &sites.back();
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
    static const int trace_uid = [] {
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_UID");
        if (text == nullptr || *text == '\0') return -1;
        return std::atoi(text);
    }();
    static const std::uint64_t trace_uid_from_us = [] {
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_UID");
        if (text == nullptr) return std::uint64_t{0u};
        const char *colon = std::strchr(text, ':');
        if (colon == nullptr) return std::uint64_t{0u};
        return static_cast<std::uint64_t>(std::strtoull(colon + 1, nullptr, 0));
    }();
    static const std::uint64_t trace_uid_count = [] {
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_UID");
        if (text == nullptr) return std::uint64_t{0u};
        const char *first = std::strchr(text, ':');
        if (first == nullptr) return std::uint64_t{0u};
        const char *second = std::strchr(first + 1, ':');
        if (second == nullptr) return std::uint64_t{200u};
        return static_cast<std::uint64_t>(std::strtoull(second + 1, nullptr, 0));
    }();
    if (trace_uid >= 0 && thread_uid == trace_uid &&
        scheduler_.now_us() >= trace_uid_from_us) {
        static std::uint64_t logged = 0u;
        if (logged++ < trace_uid_count) {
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
    }
    static const bool scene_trace =
        tow2::env_present("PSPRECOMP_TOW2_SCENE_TRACE");
    if (scene_trace) {
        const bool interesting =
            dispatch_pc == 0x088206A0u ||   // movie scene entry
            dispatch_pc == 0x08A487D0u ||   // start movie (manager, path)
            dispatch_pc == 0x08814AECu ||   // install quest/scene fields
            dispatch_pc == 0x08814628u ||   // tear down quest/scene
            dispatch_pc == 0x08AC1308u ||   // get movie manager
            dispatch_pc == 0x08AC1350u ||   // get pump object
            dispatch_pc == 0x08A4AE08u;     // title drain: queue busy check
        if (dispatch_pc == 0x08A4AE08u) {
            static std::uint64_t checks = 0u;
            ++checks;
            if (checks % 2000u == 0u) {
                const std::uint32_t manager = ctx.gpr[4];
                const std::uint32_t queue = manager + 520u;
                std::uint32_t head = 0u;
                std::uint32_t tail = 0u;
                if (runtime.memory().contains(queue + 0x24u, 8u)) {
                    head = runtime.memory().load32(queue + 0x24u);
                    tail = runtime.memory().load32(queue + 0x28u);
                }
                std::cerr << "[tow2-scene-trace] drain checks=" << checks
                          << " frame=" << present_count_
                          << " manager=" << psprecomp::hex32(manager)
                          << " head=" << psprecomp::hex32(head)
                          << " tail=" << psprecomp::hex32(tail)
                          << " pending=" << (head != tail ? 1 : 0) << "\n";
            }
        }
        if (interesting) {
            static std::uint32_t traces = 0u;
            if (traces++ < 400u) {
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
    if (dispatch_pc == 0x08A5FDBCu) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::cerr << "[tow2-title] 0x08A5FDBC caller ra="
                      << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " uid=" << thread_uid << "\n";
        }
    }
    if (dispatch_pc == 0x08814848u || dispatch_pc == 0x08817AD0u) {
        std::cerr << "[tow2-scene-caller] pc="
                  << psprecomp::hex32(dispatch_pc)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " a1=" << psprecomp::hex32(ctx.gpr[5])
                  << " uid=" << thread_uid << "\n";
    }
    if (dispatch_pc == 0x0881C224u && asset_owner_ == 0u) {
        asset_owner_ = ctx.gpr[4];
        std::cerr << "[tow2-asset-owner] this="
                  << psprecomp::hex32(asset_owner_)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " uid=" << thread_uid << "\n";
    }
    if (dispatch_pc == 0x08A59C10u) {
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
            static bool dumped = false;
            if (!dumped) {
                dumped = true;
                const std::uint32_t manager = ctx.gpr[4];
                std::cerr << "[tow2-mount] manager=" << psprecomp::hex32(manager)
                          << " guest_buffer="
                          << psprecomp::hex32(title_screen_.title_archive_buffer())
                          << " bytes=" << title_screen_.title_archive_bytes() << "\n";
                if (manager != 0u &&
                    runtime.memory().contains(manager + 16u, 8u)) {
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
            }
        }
        if (path == "title/title.arc") {
            const std::uint32_t manager = ctx.gpr[4];
            std::cerr << "[tow2-arc] manager=" << psprecomp::hex32(manager)
                      << " guest_buffer="
                      << psprecomp::hex32(title_screen_.title_archive_buffer()) << "\n";
            if (manager != 0u &&
                runtime.memory().contains(manager + 16u, 8u)) {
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
        }
        if (path.size() > 4u &&
            path.compare(path.size() - 4u, 4u, ".arc") == 0) {
            std::error_code error;
            std::filesystem::path host = runtime.translate_path(path);
            if (!std::filesystem::is_regular_file(host, error)) {
                host = runtime.game_root() / "PSP_GAME" / "USRDIR" / path;
            }
            if (std::filesystem::is_regular_file(host, error)) {
                if (inspect_archive_ != nullptr) inspect_archive_(host, path);
            }
        }
    }
    if (dispatch_pc == 0x08817298u || dispatch_pc == 0x08813874u ||
        dispatch_pc == 0x08814460u || dispatch_pc == 0x0881460Cu ||
        dispatch_pc == 0x08813F00u) {        static std::uint64_t seen = 0;
        if (seen < 40u) {
            ++seen;
            std::cerr << "[tow2-scene-caller] pc="
                      << psprecomp::hex32(dispatch_pc)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " uid=" << thread_uid << "\n";
        }
    }
    if (tow2::env_present("PSPRECOMP_TOW2_DRIVE_CONTAINER")) {
        if (drive_container_countdown_ > 0) {
            --drive_container_countdown_;
        } else if (drive_container_countdown_ == 0) {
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
                std::uint32_t text = 0x08C24000u;
                bool ok = runtime.memory().contains(text, 128u);
                if (ok) {
                    for (std::size_t i = 0; i < 128u; ++i) {
                        runtime.memory().store8(
                            text + static_cast<std::uint32_t>(i), 0u);
                    }
                    for (std::size_t i = 0; query[i] != '\0' && i < 127u; ++i) {
                        runtime.memory().store8(
                            text + static_cast<std::uint32_t>(i),
                            static_cast<std::uint8_t>(query[i]));
                    }
                }
                psprecomp::AllegrexContext manager_ctx = ctx;
                manager_ctx.set_gpr(4, 0u);
                manager_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
                const bool manager_ok = run_isolated_aot(
                    runtime, manager_ctx, 0x08AC5338u, kIsolatedReturnSentinel,
                    200000, "resolve-manager");
                const std::uint32_t manager = manager_ctx.gpr[2];
                psprecomp::AllegrexContext resolve_ctx = ctx;
                resolve_ctx.set_gpr(4, manager);
                resolve_ctx.set_gpr(5, text);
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
                if (manager != 0u &&
                    runtime.memory().contains(manager + 16u, 8u)) {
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
            }
            if (tow2::env_present("PSPRECOMP_TOW2_VFS_CHECK")) {
                psprecomp::AllegrexContext manager_ctx = ctx;
                manager_ctx.set_gpr(4, 0u);
                manager_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
                const bool manager_ok = run_isolated_aot(
                    runtime, manager_ctx, 0x08AC5338u, kIsolatedReturnSentinel,
                    200000, "vfs-manager");
                const std::uint32_t manager = manager_ctx.gpr[2];
                psprecomp::AllegrexContext find_ctx = ctx;
                find_ctx.set_gpr(4, manager);
                find_ctx.set_gpr(
                    5, 0x08C239A4u); // "TitleArchive/water_02.ppt"
                find_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
                const bool find_ok = run_isolated_aot(
                    runtime, find_ctx, 0x08A59378u, kIsolatedReturnSentinel,
                    200000, "vfs-find");
                std::cerr << "[tow2-vfs-check] manager_ok="
                          << (manager_ok ? 1 : 0) << " manager="
                          << psprecomp::hex32(manager) << " find_ok="
                          << (find_ok ? 1 : 0) << " find="
                          << psprecomp::hex32(find_ctx.gpr[2]) << "\n";
                if (manager != 0u &&
                    runtime.memory().contains(manager + 16u, 12u)) {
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
                        node = runtime.memory().load32(node);
                    }
                }
            }
        }
    }
    if (tow2::env_present("PSPRECOMP_TOW2_STATE_WATCH") &&
        watched_container_ != 0u &&
        runtime.memory().contains(watched_container_ + 1228u, 8u)) {
        const std::uint32_t state =
            runtime.memory().load32(watched_container_ + 1228u);
        if (state != last_container_state_) {
            std::cerr << "[tow2-state] " << psprecomp::hex32(last_container_state_)
                      << " -> " << psprecomp::hex32(state)
                      << " after_pc=" << psprecomp::hex32(state_prev_pc_)
                      << " uid=" << thread_uid << "\n";
            last_container_state_ = state;
        }
    }
    state_prev_pc_ = dispatch_pc;
}

void FieldFeature::scene_watch_hook(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx,
                      std::uint32_t dispatch_pc,
                      std::int32_t thread_uid) {
    static const std::vector<std::uint32_t> trace_ret = [] {
        std::vector<std::uint32_t> targets;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_RET");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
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
        return targets;
    }();
    static const std::uint64_t trace_ret_from_us = [] {
        if (const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_RET_FROM_US"))
            return static_cast<std::uint64_t>(std::strtoull(text, nullptr, 0));
        return std::uint64_t{0u};
    }();
    if (dispatch_pc == 0x08A59C10u) {
        std::cerr << "[tow2-open-ret] v0=" << psprecomp::hex32(ctx.gpr[2])
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
    if (!trace_ret.empty() && scheduler_.now_us() >= trace_ret_from_us) {
        const std::uint32_t value = ctx.gpr[2];
        for (const std::uint32_t target : trace_ret) {
            if (value != target) continue;
            static std::uint64_t logged = 0u;
            if (logged++ < 400u) {
                std::cerr << "[tow2-ret] pc=" << psprecomp::hex32(dispatch_pc)
                          << " uid=" << thread_uid
                          << " v0=" << psprecomp::hex32(value)
                          << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
            }
            break;
        }
    }
    const std::uint32_t scene =
        runtime.memory().contains(0x08D14F2Cu, 4u)
            ? runtime.memory().load32(0x08D14F2Cu) : 0u;
    std::uint32_t value = 0xFFFFFFFFu;
    if (scene != 0u && runtime.memory().contains(scene + 4u, 2u)) {
        value = runtime.memory().load16(scene + 4u);
    }
    if (scene != scene_watch_address_ || value != scene_watch_value_) {
        std::cerr << "[tow2-scene-watch] scene="
                  << psprecomp::hex32(scene)
                  << " value=" << psprecomp::hex32(value)
                  << " dispatch=" << psprecomp::hex32(dispatch_pc)
                  << " uid=" << thread_uid << "\n";
        scene_watch_address_ = scene;
        scene_watch_value_ = value;
    }
}

// Pre-chained-call variant of TRACE_PCS: logs chained calls into the listed
// target PCs, with the caller's return address and arguments.
void FieldFeature::chained_call_pre_hook(psprecomp::Runtime &,
                           psprecomp::AllegrexContext &ctx,
                           std::uint32_t target_pc,
                           std::uint32_t native_depth) {
    static const std::vector<std::uint32_t> trace_pcs = [] {
        std::vector<std::uint32_t> targets;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_PCS");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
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
        return targets;
    }();
    static const std::uint32_t chain_from_start = [] {
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_CHAIN_FROM");
        if (text == nullptr || *text == '\0') return 0u;
        return static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
    }();
    static const std::uint32_t chain_from_end = [] {
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_CHAIN_FROM");
        if (text == nullptr) return 0u;
        const char *colon = std::strchr(text, ':');
        if (colon == nullptr) return 0u;
        return static_cast<std::uint32_t>(std::strtoul(colon + 1, nullptr, 0));
    }();
    if (chain_from_end != 0u && ctx.gpr[31] >= chain_from_start &&
        ctx.gpr[31] < chain_from_end) {
        static std::uint64_t logged = 0u;
        if (logged++ < 600u) {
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
    if (trace_pcs.empty()) return;
    for (const std::uint32_t target : trace_pcs) {
        if (target_pc != target) continue;
        static std::uint64_t logged = 0u;
        if (logged++ < 600u) {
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
void FieldFeature::chained_call_return_hook(psprecomp::Runtime &,
                              psprecomp::AllegrexContext &ctx,
                              std::uint32_t target_pc,
                              std::uint32_t native_depth) {
    static const std::vector<std::uint32_t> trace_ret = [] {
        std::vector<std::uint32_t> targets;
        const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_RET");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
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
        return targets;
    }();
    static const std::uint64_t from_us = [] {
        if (const char *text = tow2::env_value("PSPRECOMP_TOW2_TRACE_RET_FROM_US"))
            return static_cast<std::uint64_t>(std::strtoull(text, nullptr, 0));
        return std::uint64_t{0u};
    }();
    if (trace_ret.empty() || scheduler_.now_us() < from_us) return;
    const std::uint32_t value = ctx.gpr[2];
    for (const std::uint32_t target : trace_ret) {
        if (value != target) continue;
        static std::uint64_t logged = 0u;
        if (logged++ < 400u) {
            std::cerr << "[tow2-chain-ret] pc=" << psprecomp::hex32(target_pc)
                      << " depth=" << native_depth
                      << " v0=" << psprecomp::hex32(value)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
        }
        break;
    }
}

// Restore the field-scene request that the charmake return path never issues.
//
// Normal field entry (around 0x0898E2FC) does, in order:
//     manager = 0x08AC5428();                 // 0x08D9B920
//     id = 0x0881460C(manager);               // returns manager+4 id if < 28
//     if (id >= 0) 0x0895F32C(0x08AC538C());  // process queued scene requests
//     0x088177C8(manager, 4, 0);              // reset manager+4 to 0xFFFF
//     0x08A11FA4(field, 0);                   // scenario spawner
//
// 0x0881460C is the gate: it reads the u16 at manager+4 and returns -1 when the
// value is 0xFFFF, so 0x0895F32C never runs. The charmake return path leaves
// manager+4 at 0xFFFF because nothing issued a scene request after the reset.
//
// PROBE, not a fix. Publishing a valid id makes the gate pass, but the request
// object 0x08DA0340 has request code 0 at +0x4C and no writer ever sets it, so
// 0x0895F32C takes its out-of-range exit and still spawns nothing. The scenario
// placement table at manager+4+0x2C2/+0x2C4 is also still empty, so 0x08A11FA4
// has no records to walk. What is missing is the request/placement producer.
//   PSPRECOMP_TOW2_SCENE_RESTORE=1            (enable)
//   PSPRECOMP_TOW2_SCENE_RESTORE_ID=<0..27>   (default 0)
//   PSPRECOMP_TOW2_LOAD_QDATA=1               (probe the qdata deserialiser)
void FieldFeature::field_scenario_model(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx) {
    if (scenario_restore_attempted_) return;
    auto &memory = runtime.memory();
    constexpr std::uint32_t kManager = 0x08D9B920u;
    constexpr std::uint32_t kField = 0x09FA02F0u;
    constexpr std::uint32_t kSceneBlock = kManager + 4u;
    if (!memory.contains(kManager + 4u, 2u)) return;
    // The block reads 0 before the manager is constructed and only becomes the
    // "no scene" marker once the manager exists. Never latch on a transient
    // value, and only act after the field has loaded its prop entities.
    if (memory.load16(kSceneBlock) != 0xFFFFu) return;
    if (!memory.contains(kField + 8u, 4u)) return;
    const std::uint32_t entityCount = memory.load32(kField + 8u);
    if (entityCount == 0u || entityCount > 64u) return;
    scenario_restore_attempted_ = true;

    std::uint32_t sceneId = 0u;
    if (const char *text = tow2::env_value("PSPRECOMP_TOW2_SCENE_RESTORE_ID")) {
        const unsigned long value = std::strtoul(text, nullptr, 0);
        if (value < 28ul) sceneId = static_cast<std::uint32_t>(value);
    }
    const std::uint32_t fieldCountBefore = memory.load32(kField + 8u);
    const std::uint8_t fieldMapId = memory.load8(kField + 0x84u);
    const std::uint8_t managerFieldId = memory.load8(kManager + 0x3BD8u);

    memory.store16(kSceneBlock, static_cast<std::uint16_t>(sceneId));

    bool queueOk = false;
    bool processOk = false;
    std::uint32_t queue = 0u;
    std::uint32_t processRet = 0u;
    // Optional: run the real scenario load (0x088177C8 with an id below 4
    // deserialises quest/qdata.bin into the scene block at manager+4 through
    // 0x088181C0). It needs the quest subsystem, so it is a separate probe.
    //   PSPRECOMP_TOW2_LOAD_QDATA=1
    if (tow2::env_present("PSPRECOMP_TOW2_LOAD_QDATA")) {
        try {
            psprecomp::AllegrexContext load_ctx = ctx;
            load_ctx.set_gpr(4, kManager);
            load_ctx.set_gpr(5, 0u);
            load_ctx.set_gpr(6, 0u);
            load_ctx.set_gpr(29, ctx.gpr[29] - 0x4000u);
            const bool loadOk = run_isolated_aot(runtime, load_ctx, 0x088177C8u,
                                                 kIsolatedReturnSentinel,
                                                 4000000, "qdata-load");
            std::cerr << "[tow2-qdata] ok=" << (loadOk ? 1 : 0)
                      << " pc=" << psprecomp::hex32(load_ctx.pc)
                      << " id=" << psprecomp::hex32(memory.load16(kSceneBlock))
                      << " records="
                      << static_cast<unsigned>(memory.load8(kSceneBlock + 0x2C2u))
                      << "\n";
        } catch (const std::exception &error) {
            std::cerr << "[tow2-qdata] exception: " << error.what() << "\n";
        } catch (...) {
            std::cerr << "[tow2-qdata] exception: unknown\n";
        }
    }
    try {
        psprecomp::AllegrexContext queue_ctx = ctx;        queue_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
        queueOk = run_isolated_aot(runtime, queue_ctx, 0x08AC538Cu,
                                   kIsolatedReturnSentinel, 20000,
                                   "scene-queue");
        queue = queue_ctx.gpr[2];
        if (queue != 0u) {
            psprecomp::AllegrexContext proc_ctx = ctx;
            proc_ctx.set_gpr(4, queue);
            proc_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
            processOk = run_isolated_aot(runtime, proc_ctx, 0x0895F32Cu,
                                         kIsolatedReturnSentinel, 400000,
                                         "scene-process");
            processRet = proc_ctx.gpr[2];
        }
    } catch (const std::exception &error) {
        std::cerr << "[tow2-scene-restore] exception: " << error.what() << "\n";
    } catch (...) {
        std::cerr << "[tow2-scene-restore] exception: unknown\n";
    }

    // Model the real producer: 0x0898E370(field, arg) is the field-setup
    // routine the charmake path never calls. It resolves the scene source for
    // id 3 (0x088103C4), applies it, and loads quest/qdata.bin through
    // 0x088177C8(manager, 3, arg).
    //   PSPRECOMP_TOW2_FIELD_SETUP=1
    //   PSPRECOMP_TOW2_FIELD_SETUP_ARG=<value passed as arg2> (default 0)
    if (tow2::env_present("PSPRECOMP_TOW2_FIELD_SETUP")) {
        std::uint32_t arg = 0u;
        if (const char *text = tow2::env_value("PSPRECOMP_TOW2_FIELD_SETUP_ARG"))
            arg = static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
        try {
            psprecomp::AllegrexContext setup_ctx = ctx;
            setup_ctx.set_gpr(4, kField);
            setup_ctx.set_gpr(5, arg);
            setup_ctx.set_gpr(29, ctx.gpr[29] - 0x6000u);
            const bool setupOk = run_isolated_aot(runtime, setup_ctx, 0x0898E370u,
                                                 kIsolatedReturnSentinel,
                                                 8000000, "field-setup");
            std::cerr << "[tow2-field-setup] ok=" << (setupOk ? 1 : 0)
                      << " arg=" << psprecomp::hex32(arg)
                      << " pc=" << psprecomp::hex32(setup_ctx.pc)
                      << " id=" << psprecomp::hex32(memory.load16(kSceneBlock))
                      << " scenario="
                      << static_cast<unsigned>(memory.load8(kManager + 0x3BD8u))
                      << " records="
                      << static_cast<unsigned>(memory.load8(kSceneBlock + 0x2C2u))
                      << " field_scenario="
                      << static_cast<unsigned>(memory.load8(kField + 0x17u))
                      << " entities=" << memory.load32(kField + 8u)
                      << "\n";
        } catch (const std::exception &error) {
            std::cerr << "[tow2-field-setup] exception: " << error.what()
                      << " records="
                      << static_cast<unsigned>(memory.load8(kSceneBlock + 0x2C2u))
                      << " entities=" << memory.load32(kField + 8u) << "\n";
        } catch (...) {
            std::cerr << "[tow2-field-setup] exception: unknown\n";
        }
    }

    const std::uint16_t afterId =
        memory.contains(kSceneBlock, 2u) ? memory.load16(kSceneBlock) : 0xFFFFu;
    const std::uint32_t fieldCountAfter = memory.load32(kField + 8u);
    const std::uint32_t entity0 =
        memory.contains(kField + 4u, 4u) ? memory.load32(memory.load32(kField + 4u)) : 0u;
    std::cerr << "[tow2-scene-restore] id=" << sceneId
              << " field_map=" << static_cast<unsigned>(fieldMapId)
              << " manager_field=" << static_cast<unsigned>(managerFieldId)
              << " queue_ok=" << (queueOk ? 1 : 0)
              << " queue=" << psprecomp::hex32(queue)
              << " process_ok=" << (processOk ? 1 : 0)
              << " ret=" << psprecomp::hex32(processRet)
              << " id_after=" << psprecomp::hex32(afterId)
              << " entities " << fieldCountBefore << "->" << fieldCountAfter
              << " entity0=" << psprecomp::hex32(entity0)
              << " t_us=" << scheduler_.now_us() << "\n";
}

// Model the field's own actor-list producer with one extra slot.
//
// The list that actually gets built is created by 0x0897E16C, captured as
//     0x0897E16C(field=0x09FA02F0, a1=0x08C99738, a2=0x09FA3B44, a3=0)
// from 0x08980A5C. It reads the actor count as a byte from the scene table and
// mallocs one 0x340-byte entity per slot (0x0897E648), initialising each with
// 0x0897FCDC. Bumping that count by one and re-running the producer is the
// narrowest way to ask the game itself for a thirteenth actor.
//   PSPRECOMP_TOW2_ACTOR_APPEND=1
void FieldFeature::field_actor_append_model(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx) {
    if (actor_append_done_) return;
    auto &memory = runtime.memory();
    constexpr std::uint32_t kField = 0x09FA02F0u;
    constexpr std::uint32_t kSceneTable = 0x09FA3B44u;
    constexpr std::uint32_t kDefinitions = 0x08C99738u;
    if (!memory.contains(kField + 8u, 4u)) return;
    const std::uint32_t count = memory.load32(kField + 8u);
    if (count != 12u) return;   // wait for the normal setup to finish
    if (!memory.contains(kSceneTable + 0x40u, 4u)) return;
    actor_append_done_ = true;

    const std::uint8_t at38 = memory.load8(kSceneTable + 0x38u);
    const std::uint8_t at3c = memory.load8(kSceneTable + 0x3Cu);
    std::uint32_t countOffset = 0u;
    if (at38 == 12u) countOffset = 0x38u;
    else if (at3c == 12u) countOffset = 0x3Cu;
    std::cerr << "[tow2-actor-append] count=" << count
              << " table+38=" << static_cast<unsigned>(at38)
              << " table+3C=" << static_cast<unsigned>(at3c)
              << " offset=" << countOffset << "\n";
    if (countOffset == 0u) return;
    memory.store8(kSceneTable + countOffset,
                  static_cast<std::uint8_t>(count + 1u));

    // Optionally hand the producer a RAM copy of the map-definition table with
    // one extra row, instead of the read-only image table.
    //   PSPRECOMP_TOW2_ACTOR_TABLE_COPY=1
    std::uint32_t definitions = kDefinitions;
    if (tow2::env_present("PSPRECOMP_TOW2_ACTOR_TABLE_COPY")) {
        constexpr std::uint32_t kRows = 12u;
        constexpr std::uint32_t kStride = 0x30u;
        constexpr std::uint32_t kBytes = kRows * kStride;
        try {
            psprecomp::AllegrexContext alloc = ctx;
            alloc.set_gpr(4, kBytes + kStride);
            alloc.set_gpr(29, ctx.gpr[29] - 0x2000u);
            if (run_isolated_aot(runtime, alloc, 0x08A76974u,
                                 kIsolatedReturnSentinel, 40000,
                                 "table-alloc")) {
                const std::uint32_t copy = alloc.gpr[2];
                if (copy != 0u && memory.contains(copy, kBytes + kStride) &&
                    memory.contains(kDefinitions, kBytes)) {
                    for (std::uint32_t offset = 0u; offset < kBytes; offset += 4u)
                        memory.store32(copy + offset,
                                       memory.load32(kDefinitions + offset));
                    for (std::uint32_t offset = 0u; offset < kStride; offset += 4u)
                        memory.store32(copy + kBytes + offset,
                                       memory.load32(kDefinitions + offset));
                    definitions = copy;
                    std::cerr << "[tow2-actor-append] table copy="
                              << psprecomp::hex32(copy) << " rows=" << kRows + 1u
                              << " stride=" << psprecomp::hex32(kStride) << "\n";
                }
            }
        } catch (const std::exception &error) {
            std::cerr << "[tow2-actor-append] table copy failed: "
                      << error.what() << "\n";
        }
    }

    try {
        psprecomp::AllegrexContext call = ctx;
        call.set_gpr(4, kField);
        call.set_gpr(5, definitions);
        call.set_gpr(6, kSceneTable);
        call.set_gpr(7, 0u);
        call.set_gpr(8, 0u);
        call.set_gpr(9, 0u);
        call.set_gpr(10, 0u);
        call.set_gpr(29, ctx.gpr[29] - 0x4000u);
        const bool ok = run_isolated_aot(runtime, call, 0x0897E16Cu,
                                        kIsolatedReturnSentinel, 4000000,
                                        "actor-append");
        std::cerr << "[tow2-actor-append] ok=" << (ok ? 1 : 0)
                  << " pc=" << psprecomp::hex32(call.pc)
                  << " entities=" << memory.load32(kField + 8u)
                  << " array=" << psprecomp::hex32(memory.load32(kField + 4u))
                  << " table_count="
                  << static_cast<unsigned>(memory.load8(kSceneTable + countOffset))
                  << "\n";
    } catch (const std::exception &error) {
        std::cerr << "[tow2-actor-append] exception: " << error.what()
                  << " entities=" << memory.load32(kField + 8u) << "\n";
    } catch (...) {
        std::cerr << "[tow2-actor-append] exception: unknown\n";
    }
}

} // namespace tow2::features::field
