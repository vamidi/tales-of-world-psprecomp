// Field/scene models for ToW2. See tow2_field.hpp for the guest memory map
// and environment switches.
#include "tow2_field.hpp"

#include "tow2_env.hpp"
#include "tow2_isolated_aot.hpp"

#include "psprecomp/common.hpp"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>

namespace tow2::features::field {
namespace {

// Sentinel `ra` for synchronous isolated guest calls (never a registered PC).
constexpr std::uint32_t kIsolatedReturnSentinel = 0xDEADBEEFu;

} // namespace

FieldFeature::FieldFeature(
    Scheduler &scheduler,
    const std::uint64_t &present_count,
    const character_creation::CharacterCreationFeature &character_creation)
    : scheduler_(scheduler),
      present_count_(present_count),
      character_creation_(character_creation) {}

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

void FieldFeature::retire_opening_trigger(psprecomp::GuestMemory &memory,
                                          std::uint32_t leader,
                                          std::uint32_t trigger) {
    // Retire the opening-event trigger.
    memory.store32(leader + 4404u, 0xFFFFFFFFu);
    memory.store32(leader + 4408u, 0u);
    if (retired_field_triggers_++ < 8u) {
        std::cerr << "[tow2-field] retire trigger="
                  << psprecomp::hex32(trigger)
                  << " frame=" << present_count_
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
}

void FieldFeature::attach_field_actor(psprecomp::GuestMemory &memory,
                                      std::uint32_t field,
                                      std::uint32_t entities,
                                      std::uint32_t player) {
    // Model the scenario's actor spawn. The actor getter (0x08A0F9C4) reads
    // the pointer array at scene+4 and the count at scene+8; the actor update
    // (0x08A10A3C) walks the field actor list at field+0x0C and drives the
    // controller at scene+708+id*32. Entity 0 is the player.
    constexpr std::uint32_t kScene = 0x08D9B920u;
    constexpr std::uint32_t kController = kScene + 708u;
    memory.store32(kScene + 4u, entities);
    memory.store32(kScene + 8u, 1u);
    memory.store32(kController + 0u, player);
    memory.store8(kController + 1u, 0u);
    memory.store16(kController + 2u, 0u);
    memory.store8(kController + 28u, 1u);
    memory.store8(field + 0x0Cu, 0u);
    memory.store8(field + 0x0Du, 0xFFu);
    // Player-control movement list: 0x08DA0880+0xE4 is
    // walked by 0x0882F650 and drives each actor through
    // its vtable +68. The charmake confirm allocates the
    // 25520-byte character object; use it as the movement
    // actor once captured.
    constexpr std::uint32_t kListBuffer = 0x09F80000u;
    const std::uint32_t character = character_creation_.character_object();
    if (character != 0u &&
        memory.contains(kListBuffer, 4u) &&
        memory.contains(character + 0xA0u, 4u)) {
        memory.store32(kListBuffer, character);
        memory.store32(0x08DA0964u, kListBuffer);
        memory.store32(character + 0xA0u, 0x80u);
    } else {
        memory.store32(0x08DA0964u, 0x08F37000u);
        memory.store32(player + 0xA0u, 0x80u);
    }
}

void FieldFeature::restore_skit_camera_target(
    psprecomp::GuestMemory &memory,
    std::uint32_t leader) {
    // The game installs the correct camera target node after the skit
    // (0x08DA1E40) and then clears it when the scenario is missing. Restore
    // the target-list node 0x08A3AA98 expects (0x08DA1DD0, not the leader
    // target node 0x08DA1E40, which it would treat as an empty list with
    // count 0) once the skit controller has finished (state -1).
    constexpr std::uint32_t kSkitController = 0x08DA0350u;
    constexpr std::uint32_t kTargetListNode = 0x08DA1DD0u;
    const std::uint32_t skitState =
        memory.contains(kSkitController, 4u)
            ? memory.load32(kSkitController) : 0u;
    if (skitState == 0xFFFFFFFFu) {
        memory.store8(leader + 4433u, 0x0Du);
        memory.store32(leader + 4468u, kTargetListNode);
    }
}

void FieldFeature::apply_field_control(psprecomp::Runtime &runtime) {
    // Field control model: the charmake -> field transition zeroes the scene
    // manager and never attaches the player to the leader (leader+0x1151 bit
    // 0 stays set, leader+0x1174 is null). Reattach the first field entity and
    // leave event/camera mode so the field accepts movement.
    // PSPRECOMP_TOW2_FIELD_CONTROL=1 enables it.
    if (!tow2::env_present("PSPRECOMP_TOW2_FIELD_CONTROL")) return;
    auto &memory = runtime.memory();
    constexpr std::uint32_t kLeader = 0x09FA1100u;
    constexpr std::uint32_t kField = 0x09FA02F0u;
    if (!memory.contains(kField + 4u, 4u) ||
        !memory.contains(kLeader + 4468u, 4u)) {
        return;
    }
    const std::uint32_t entities = memory.load32(kField + 4u);
    const std::uint32_t player =
        memory.contains(entities, 4u)
            ? memory.load32(entities) : 0u;
    const std::uint32_t trigger = memory.load32(kLeader + 4404u);
    if (player != 0u && trigger != 0xFFFFFFFFu)
        retire_opening_trigger(memory, kLeader, trigger);
    constexpr std::uint32_t kScene = 0x08D9B920u;
    constexpr std::uint32_t kController = kScene + 708u;
    if (player == 0u || !memory.contains(kController, 0x20u)) return;
    attach_field_actor(memory, kField, entities, player);
    restore_skit_camera_target(memory, kLeader);
}

std::uint32_t FieldFeature::configured_scene_id() const {
    std::uint32_t sceneId = 0u;
    if (const char *text = tow2::env_value("PSPRECOMP_TOW2_SCENE_RESTORE_ID")) {
        const unsigned long value = std::strtoul(text, nullptr, 0);
        if (value < 28ul) sceneId = static_cast<std::uint32_t>(value);
    }
    return sceneId;
}

void FieldFeature::probe_qdata_load(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx,
                                    std::uint32_t manager,
                                    std::uint32_t scene_block) {
    // Optional: run the real scenario load (0x088177C8 with an id below 4
    // deserialises quest/qdata.bin into the scene block at manager+4 through
    // 0x088181C0). It needs the quest subsystem, so it is a separate probe.
    //   PSPRECOMP_TOW2_LOAD_QDATA=1
    try {
        psprecomp::AllegrexContext load_ctx = ctx;
        load_ctx.set_gpr(4, manager);
        load_ctx.set_gpr(5, 0u);
        load_ctx.set_gpr(6, 0u);
        load_ctx.set_gpr(29, ctx.gpr[29] - 0x4000u);
        const bool loadOk = run_isolated_aot(runtime, load_ctx, 0x088177C8u,
                                             kIsolatedReturnSentinel,
                                             4000000, "qdata-load");
        std::cerr << "[tow2-qdata] ok=" << (loadOk ? 1 : 0)
                  << " pc=" << psprecomp::hex32(load_ctx.pc)
                  << " id=" << psprecomp::hex32(
                         runtime.memory().load16(scene_block))
                  << " records="
                  << static_cast<unsigned>(
                         runtime.memory().load8(scene_block + 0x2C2u))
                  << "\n";
    } catch (const std::exception &error) {
        std::cerr << "[tow2-qdata] exception: " << error.what() << "\n";
    } catch (...) {
        std::cerr << "[tow2-qdata] exception: unknown\n";
    }
}

FieldFeature::SceneQueueResult FieldFeature::run_scene_queue(
    psprecomp::Runtime &runtime,
    psprecomp::AllegrexContext &ctx) {
    SceneQueueResult result;
    try {
        psprecomp::AllegrexContext queue_ctx = ctx;
        queue_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
        result.queue_ok = run_isolated_aot(runtime, queue_ctx, 0x08AC538Cu,
                                           kIsolatedReturnSentinel, 20000,
                                           "scene-queue");
        result.queue = queue_ctx.gpr[2];
        if (result.queue != 0u) {
            psprecomp::AllegrexContext proc_ctx = ctx;
            proc_ctx.set_gpr(4, result.queue);
            proc_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
            result.process_ok = run_isolated_aot(runtime, proc_ctx, 0x0895F32Cu,
                                                 kIsolatedReturnSentinel, 400000,
                                                 "scene-process");
            result.process_ret = proc_ctx.gpr[2];
        }
    } catch (const std::exception &error) {
        std::cerr << "[tow2-scene-restore] exception: " << error.what() << "\n";
    } catch (...) {
        std::cerr << "[tow2-scene-restore] exception: unknown\n";
    }
    return result;
}

void FieldFeature::probe_field_setup(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx,
                                     std::uint32_t field,
                                     std::uint32_t scene_block,
                                     std::uint32_t manager) {
    // Model the real producer: 0x0898E370(field, arg) is the field-setup
    // routine the charmake path never calls. It resolves the scene source for
    // id 3 (0x088103C4), applies it, and loads quest/qdata.bin through
    // 0x088177C8(manager, 3, arg).
    //   PSPRECOMP_TOW2_FIELD_SETUP=1
    //   PSPRECOMP_TOW2_FIELD_SETUP_ARG=<value passed as arg2> (default 0)
    std::uint32_t arg = 0u;
    if (const char *text = tow2::env_value("PSPRECOMP_TOW2_FIELD_SETUP_ARG"))
        arg = static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
    auto &memory = runtime.memory();
    try {
        psprecomp::AllegrexContext setup_ctx = ctx;
        setup_ctx.set_gpr(4, field);
        setup_ctx.set_gpr(5, arg);
        setup_ctx.set_gpr(29, ctx.gpr[29] - 0x6000u);
        const bool setupOk = run_isolated_aot(runtime, setup_ctx, 0x0898E370u,
                                              kIsolatedReturnSentinel,
                                              8000000, "field-setup");
        std::cerr << "[tow2-field-setup] ok=" << (setupOk ? 1 : 0)
                  << " arg=" << psprecomp::hex32(arg)
                  << " pc=" << psprecomp::hex32(setup_ctx.pc)
                  << " id=" << psprecomp::hex32(
                         memory.load16(scene_block))
                  << " scenario="
                  << static_cast<unsigned>(memory.load8(manager + 0x3BD8u))
                  << " records="
                  << static_cast<unsigned>(memory.load8(scene_block + 0x2C2u))
                  << " field_scenario="
                  << static_cast<unsigned>(memory.load8(field + 0x17u))
                  << " entities=" << memory.load32(field + 8u)
                  << "\n";
    } catch (const std::exception &error) {
        std::cerr << "[tow2-field-setup] exception: " << error.what()
                  << " records="
                  << static_cast<unsigned>(memory.load8(scene_block + 0x2C2u))
                  << " entities=" << memory.load32(field + 8u) << "\n";
    } catch (...) {
        std::cerr << "[tow2-field-setup] exception: unknown\n";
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

    const std::uint32_t sceneId = configured_scene_id();
    const std::uint32_t fieldCountBefore = memory.load32(kField + 8u);
    const std::uint8_t fieldMapId = memory.load8(kField + 0x84u);
    const std::uint8_t managerFieldId = memory.load8(kManager + 0x3BD8u);

    memory.store16(kSceneBlock, static_cast<std::uint16_t>(sceneId));
    if (tow2::env_present("PSPRECOMP_TOW2_LOAD_QDATA")) {
        probe_qdata_load(runtime, ctx, kManager, kSceneBlock);
    }
    const SceneQueueResult queue = run_scene_queue(runtime, ctx);
    if (tow2::env_present("PSPRECOMP_TOW2_FIELD_SETUP")) {
        probe_field_setup(runtime, ctx, kField, kSceneBlock, kManager);
    }

    const std::uint16_t afterId =
        memory.contains(kSceneBlock, 2u) ? memory.load16(kSceneBlock) : 0xFFFFu;
    const std::uint32_t fieldCountAfter = memory.load32(kField + 8u);
    const std::uint32_t entity0 =
        memory.contains(kField + 4u, 4u)
            ? memory.load32(memory.load32(kField + 4u)) : 0u;
    std::cerr << "[tow2-scene-restore] id=" << sceneId
              << " field_map=" << static_cast<unsigned>(fieldMapId)
              << " manager_field=" << static_cast<unsigned>(managerFieldId)
              << " queue_ok=" << (queue.queue_ok ? 1 : 0)
              << " queue=" << psprecomp::hex32(queue.queue)
              << " process_ok=" << (queue.process_ok ? 1 : 0)
              << " ret=" << psprecomp::hex32(queue.process_ret)
              << " id_after=" << psprecomp::hex32(afterId)
              << " entities " << fieldCountBefore << "->" << fieldCountAfter
              << " entity0=" << psprecomp::hex32(entity0)
              << " t_us=" << scheduler_.now_us() << "\n";
}

std::uint32_t FieldFeature::actor_definition_table(
    psprecomp::Runtime &runtime,
    psprecomp::AllegrexContext &ctx,
    std::uint32_t definitions) {
    // Optionally hand the producer a RAM copy of the map-definition table with
    // one extra row, instead of the read-only image table.
    //   PSPRECOMP_TOW2_ACTOR_TABLE_COPY=1
    if (!tow2::env_present("PSPRECOMP_TOW2_ACTOR_TABLE_COPY")) return definitions;
    constexpr std::uint32_t kRows = 12u;
    constexpr std::uint32_t kStride = 0x30u;
    constexpr std::uint32_t kBytes = kRows * kStride;
    auto &memory = runtime.memory();
    try {
        psprecomp::AllegrexContext alloc = ctx;
        alloc.set_gpr(4, kBytes + kStride);
        alloc.set_gpr(29, ctx.gpr[29] - 0x2000u);
        if (run_isolated_aot(runtime, alloc, 0x08A76974u,
                             kIsolatedReturnSentinel, 40000,
                             "table-alloc")) {
            const std::uint32_t copy = alloc.gpr[2];
            if (copy != 0u && memory.contains(copy, kBytes + kStride) &&
                memory.contains(definitions, kBytes)) {
                for (std::uint32_t offset = 0u; offset < kBytes; offset += 4u)
                    memory.store32(copy + offset,
                                   memory.load32(definitions + offset));
                for (std::uint32_t offset = 0u; offset < kStride; offset += 4u)
                    memory.store32(copy + kBytes + offset,
                                   memory.load32(definitions + offset));
                std::cerr << "[tow2-actor-append] table copy="
                          << psprecomp::hex32(copy) << " rows=" << kRows + 1u
                          << " stride=" << psprecomp::hex32(kStride) << "\n";
                return copy;
            }
        }
    } catch (const std::exception &error) {
        std::cerr << "[tow2-actor-append] table copy failed: "
                  << error.what() << "\n";
    }
    return definitions;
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

    const std::uint32_t definitions =
        actor_definition_table(runtime, ctx, kDefinitions);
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
