#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow2_scheduler.hpp"
#include "features/tow2_title_screen.hpp"
#include "features/tow2_character_creation.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Field/scene models and tracing hooks for Tales of the World: Radiant
// Mythology 2.
//
// This feature covers the transition from the title/character-creation scene
// into the playable field and the reverse-engineering probes around it:
//
//   * scene restore / qdata probe (field_scenario_model):
//     restores the missing field-scene request when the scene manager's block
//     is at 0xFFFF and the field has entities, optionally loads quest/qdata.bin
//     and runs the field-setup routine;
//   * actor append model (field_actor_append_model):
//     bumps the scene actor table count from 12 to 13 and re-runs the game's
//     own actor-list producer;
//   * field control model (apply_field_control, called per displayed frame):
//     reattaches the captured character object as the player movement actor
//     and retires the opening-event trigger;
//   * scene tracing hooks:
//     pre/post dispatch hooks for SCENE_TRACE/SCENE_WATCH/TRACE_PCS/TRACE_RA/
//     TRACE_A0/TRACE_UID/TRACE_RET plus chained-call hooks, and the
//     container-drive/container-state diagnostics.
//
// Guest memory interpreted
// ------------------------
//   0x08D14F2C  active scene pointer (u16 scene id at +4)
//   0x08D9B920  scene manager (manager+4 scene block id, +0x3BF4 scene impl,
//               +0x3BF0 scene id) and its scene/actor table around +708
//   0x09FA02F0  field object (field+4 entity array, field+8 entity count)
//   0x09FA1100  player leader (leader+0x1151 mode byte, +0x1174 camera target,
//               +0x1134 opening-event trigger, +0x8 leader target node)
//   0x09FA3B44  scene actor table (byte count at +0x38/+0x3C)
//   0x08C99738  read-only map-definition table (12 rows x 0x30 bytes)
//   0x08DA0964  pointer to the active player-control movement list
//   0x08DA0350  skit controller state (-1 finished)
//   0x08C44B08  asset-container vtable scanned by the container diagnostics
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW2_FIELD_CONTROL=1      field control model + character
//                                       allocation capture (see charmake)
//   PSPRECOMP_TOW2_SCENE_RESTORE=1      enable scene restore/qdata probe
//   PSPRECOMP_TOW2_SCENE_RESTORE_ID=    scene id to restore (default 0)
//   PSPRECOMP_TOW2_LOAD_QDATA=1         probe the qdata deserialiser
//   PSPRECOMP_TOW2_FIELD_SETUP=1        probe field setup routine
//   PSPRECOMP_TOW2_FIELD_SETUP_ARG=     argument for field setup (default 0)
//   PSPRECOMP_TOW2_ACTOR_APPEND=1       enable actor append model
//   PSPRECOMP_TOW2_ACTOR_TABLE_COPY=1   give the producer a RAM table copy
//   PSPRECOMP_TOW2_SCENE_TRACE=1        log scene/movie/quest entry points
//   PSPRECOMP_TOW2_SCENE_WATCH=1        watch the active scene pointer/id
//   PSPRECOMP_TOW2_TRACE_PCS=...        trace sorted dispatch PCs (pre hook)
//   PSPRECOMP_TOW2_TRACE_PCS_FROM_US=   only log after this scheduler time
//   PSPRECOMP_TOW2_TRACE_RA=...         trace return addresses
//   PSPRECOMP_TOW2_TRACE_A0=...         trace callers with object in a0
//   PSPRECOMP_TOW2_TRACE_UID=...        trace one thread uid (optional range)
//   PSPRECOMP_TOW2_TRACE_RET=...        trace v0 return values (post hook)
//   PSPRECOMP_TOW2_TRACE_RET_FROM_US=   only log returns after this time
//   PSPRECOMP_TOW2_TRACE_CHAIN_FROM=... trace chained calls from an address
//   PSPRECOMP_TOW2_DRIVE_CONTAINER=1    arm the container-drive diagnostic
//   PSPRECOMP_TOW2_STATE_WATCH=1        watch container state at +1228
//   PSPRECOMP_TOW2_RESOLVE=...          probe the VFS resolver path
//   PSPRECOMP_TOW2_VFS_CHECK=1          probe the VFS mount table
namespace tow2::features::field {

class FieldFeature {
public:
    // Used by the scene open-trace to inspect .arc archives through the HLE
    // core's EZBIND reader without coupling this feature to its implementation.
    using ArchiveInspector = void (*)(const std::filesystem::path &host_path,
                                      const std::string &psp_path);

    FieldFeature(Scheduler &scheduler, const std::uint64_t &present_count,
                 const title_screen::TitleScreenFeature &title_screen,
                 const character_creation::CharacterCreationFeature &character_creation);
    FieldFeature(const FieldFeature &) = delete;
    FieldFeature &operator=(const FieldFeature &) = delete;

    // Called from register_hle before the runtime starts. Installs the
    // pre/post dispatch and chained-call tracing hooks when their env gates
    // are set.
    void set_archive_inspector(ArchiveInspector inspector);
    void register_hooks();

    // Called when the title mount thread has started: arms the one-shot
    // container-drive diagnostic when PSPRECOMP_TOW2_DRIVE_CONTAINER is set.
    void on_title_mount_started();

    // Called once per displayed frame from sceDisplaySetFrameBuf. Runs the
    // field control model, scene restore and actor append probes according to
    // their environment gates.
    void on_frame(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // The `this` captured from the scene registration method 0x0881C224,
    // used by the shutdown diagnostics.
    std::uint32_t asset_owner() const;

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

    // Pre-dispatch (scene_caller_hook) diagnostics; each handles one filter.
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

    // Post-dispatch (scene_watch_hook) and chained-call diagnostics.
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

    // Field control model helpers.
    void retire_opening_trigger(psprecomp::GuestMemory &memory,
                                std::uint32_t leader,
                                std::uint32_t trigger);
    void attach_field_actor(psprecomp::GuestMemory &memory,
                            std::uint32_t field,
                            std::uint32_t entities,
                            std::uint32_t player);
    void restore_skit_camera_target(psprecomp::GuestMemory &memory,
                                    std::uint32_t leader);

    // Scene restore / qdata probe helpers.
    struct SceneQueueResult {
        bool queue_ok = false;
        bool process_ok = false;
        std::uint32_t queue = 0u;
        std::uint32_t process_ret = 0u;
    };

    std::uint32_t configured_scene_id() const;
    void probe_qdata_load(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx,
                          std::uint32_t manager,
                          std::uint32_t scene_block);
    SceneQueueResult run_scene_queue(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx);
    void probe_field_setup(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx,
                           std::uint32_t field,
                           std::uint32_t scene_block,
                           std::uint32_t manager);

    // Actor append model helpers.
    std::uint32_t actor_definition_table(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx,
                                         std::uint32_t definitions);

    void field_scenario_model(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx);
    void field_actor_append_model(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx);
    void apply_field_control(psprecomp::Runtime &runtime);

    // Trace filters parsed in register_hooks(). Keeping them in the feature
    // avoids repeated environment parsing and hidden function-local statics.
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

    // Diagnostics counters/one-shot latches (formerly function-local statics).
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

    Scheduler &scheduler_;
    const std::uint64_t &present_count_;
    const title_screen::TitleScreenFeature &title_screen_;
    const character_creation::CharacterCreationFeature &character_creation_;
    ArchiveInspector inspect_archive_ = nullptr;

    // Scene/container watch state.
    std::uint32_t scene_watch_address_ = 0u;
    std::uint32_t scene_watch_value_ = 0xFFFFFFFFu;
    std::uint32_t asset_owner_ = 0u;
    int drive_container_countdown_ = -1;
    std::uint32_t watched_container_ = 0u;
    std::uint32_t last_container_state_ = 0xFFFFFFFFu;
    std::uint32_t state_prev_pc_ = 0u;

    // One-shot model latches.
    bool scenario_restore_attempted_ = false;
    bool actor_append_done_ = false;
    std::uint32_t retired_field_triggers_ = 0u;

    static FieldFeature *s_active_;
};

} // namespace tow2::features::field
