#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow2_scheduler.hpp"
#include "features/gameplay/tow2_character_creation.hpp"

#include <cstdint>

// Field/scene models for Tales of the World: Radiant Mythology 2.
//
// This feature owns the game-flow models that bridge the title/character
// creation scene into the playable field:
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
//     and retires the opening-event trigger.
//
// Reverse-engineering tracing hooks and display diagnostics live in
// features/tow2_diagnostics.{hpp,cpp}; skit pacing lives in
// features/tow2_skit.{hpp,cpp}.
//
// Guest memory interpreted
// ------------------------
//   0x08D9B920  scene manager (manager+4 scene block id, +0x3BF4 scene impl,
//               +0x3BF0 scene id) and its scene/actor table around +708
//   0x09FA02F0  field object (field+4 entity array, field+8 entity count,
//               +0x0C/+0x0D actor list heads, +0x17 field scenario byte,
//               +0x84 map id)
//   0x09FA1100  player leader (leader+0x1134 opening-event trigger,
//               +0x1151 mode byte, +0x1174 camera target, +0x8 target node)
//   0x09FA3B44  scene actor table (byte count at +0x38/+0x3C)
//   0x08C99738  read-only map-definition table (12 rows x 0x30 bytes)
//   0x08DA0964  pointer to the active player-control movement list
//   0x08DA0350  skit controller state (-1 finished)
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
namespace tow2::features::field {

class FieldFeature {
public:
    FieldFeature(Scheduler &scheduler, const std::uint64_t &present_count,
                 const character_creation::CharacterCreationFeature &character_creation);
    FieldFeature(const FieldFeature &) = delete;
    FieldFeature &operator=(const FieldFeature &) = delete;

    // Called once per displayed frame from sceDisplaySetFrameBuf. Runs the
    // field control model, scene restore and actor append probes according to
    // their environment gates.
    void on_frame(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

private:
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

    Scheduler &scheduler_;
    const std::uint64_t &present_count_;
    const character_creation::CharacterCreationFeature &character_creation_;

    // One-shot model latches.
    bool scenario_restore_attempted_ = false;
    bool actor_append_done_ = false;
    std::uint32_t retired_field_triggers_ = 0u;
};

} // namespace tow2::features::field
