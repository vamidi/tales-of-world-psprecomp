#pragma once

#include "psprecomp/guest_memory.hpp"
#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <vector>

// Field/town/quest task models and diagnostics for ToW1.
//
// What this feature does
// ----------------------
// The game drives its story flow through a task table: the active task asks
// the task manager for a numeric request (e.g. "enter town", "open quest
// list") and the manager runs the matching task routine. In the native port
// these optional probes let a test harness jump to the Town task or inject a
// task request after the character-name OSK:
//
//   * FORCE_TOWN_AT_PRESENT invokes the Town task (0x08828570) once a safe
//     dispatch boundary is reached at the requested post-OSK present count;
//   * REQUEST_TASK_AT_PRESENT/_INDEX calls the guest task-request setter
//     (0x088062A0) at a dispatch boundary, letting the normal task loop pick
//     up the requested task;
//   * AUTO_GUILD detects the Ailily town menu from framebuffer colors and
//     auto-confirms the selected Guild entry with Circle (0x2000) for 5
//     frames;
//   * SCENE_DIAG logs the guest task/scene object chain once per second and
//     during the title transition window.
//
// All probes are off by default and never modify guest state unless their
// environment switch is set.
//
// Guest memory / entry points this feature observes
// ------------------------------------------------
//   0x08828570  guest Town task routine (task table entry named "Town")
//   0x088062A0  guest task-request setter: next request = a0
//   0x08804000  isolated-call return sentinel (already loaded image base)
//   0x08D42224  task queue head pointer dumped by the transition diagnostic
//   0x08D42228  task object pointer; +60 is the intrusive list sentinel
//   node+8      element pointer in the task list node
//   element+48  visibility object pointer; vis+4 is the visible byte
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_FORCE_TOWN_AT_PRESENT=N
//       Run the Town task once at post-OSK present N. Circle is held while
//       the task runs so the town menu confirms index 0 (Guild).
//   PSPRECOMP_TOW1_REQUEST_TASK_AT_PRESENT=N
//       Call the task-request setter once at post-OSK present N.
//   PSPRECOMP_TOW1_REQUEST_TASK_INDEX=I
//       Request index passed to the setter (default 1).
//   PSPRECOMP_TOW1_AUTO_GUILD=1
//       Detect the town menu (white list panel + pink selection bar + blue
//       sea/sky illustration) and schedule Circle for 5 frames, at most once
//       per 30 presents.
//   PSPRECOMP_TOW1_SCENE_DIAG=1
//       Log the task/scene object chain periodically and during title.
namespace tow1::features::field_town {

class FieldTownFeature {
public:
    // Process-wide instance shared by bootstrap (task probes) and the window
    // presenter (frame observers). Only one guest runs per process.
    static FieldTownFeature &instance();

    FieldTownFeature(const FieldTownFeature &) = delete;
    FieldTownFeature &operator=(const FieldTownFeature &) = delete;

    // Reads FORCE_TOWN_AT_PRESENT / REQUEST_TASK_AT_PRESENT / _INDEX and arms
    // the corresponding runtime pre-dispatch hook. Safe to call once during
    // bootstrap before window_start()/runtime.run().
    void arm_bootstrap_hooks(psprecomp::Runtime &runtime);

    // Called once per presented 480x272 RGBA frame with the absolute present
    // count. Implements AUTO_GUILD detection and schedules the Circle press.
    void observe_present_frame(const std::vector<std::uint32_t> &frame,
                               std::uint32_t present_count);

    // Called once per presented frame after the frame observers. Implements
    // the SCENE_DIAG task/scene object-chain log.
    void observe_scene_state(const psprecomp::GuestMemory &memory,
                             std::uint32_t present_count);

private:
    FieldTownFeature() = default;

    // True when the frame contains the Ailily town menu's white left panel,
    // pink selected-row bar and blue sea/sky illustration on the right.
    [[nodiscard]] static bool looks_like_town_menu(
        const std::vector<std::uint32_t> &frame);

    // Runtime pre-dispatch hook adapters (runtime stores plain function
    // pointers, so they forward to the singleton instance).
    static void request_task_pre_dispatch_entry(psprecomp::Runtime &runtime,
                                                psprecomp::AllegrexContext &ctx,
                                                std::uint32_t dispatch_pc,
                                                std::int32_t thread_uid);
    void request_task_pre_dispatch(psprecomp::Runtime &runtime,
                                   psprecomp::AllegrexContext &ctx,
                                   std::uint32_t dispatch_pc,
                                   std::int32_t thread_uid);

    static void force_town_pre_dispatch_entry(psprecomp::Runtime &runtime,
                                              psprecomp::AllegrexContext &ctx,
                                              std::uint32_t dispatch_pc,
                                              std::int32_t thread_uid);
    void force_town_pre_dispatch(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx,
                                 std::uint32_t dispatch_pc,
                                 std::int32_t thread_uid);

    // Return sentinel for isolated guest calls into the task routines.
    static constexpr std::uint32_t kForceReturnSentinel = 0x08804000u;

    // FORCE_TOWN probe state: saved interrupted context, whether the Town
    // task is currently executing, whether it already fired, target present.
    psprecomp::AllegrexContext force_saved_context_{};
    bool force_active_ = false;
    bool force_used_ = false;
    std::uint32_t force_target_present_ = 0u;

    // REQUEST_TASK probe state: target post-OSK present, requested task index
    // (default 1), and whether the setter already ran.
    std::uint32_t request_target_present_ = 0u;
    std::uint32_t request_task_index_ = 1u;
    bool request_used_ = false;

    // AUTO_GUILD state: absolute present count of the last auto-confirm so
    // the detector triggers at most once per 30 presented frames.
    std::uint32_t auto_guild_last_trigger_ = 0u;

    // SCENE_DIAG state: last whole second that was logged (0xFFFFFFFF = none).
    std::uint32_t scene_diag_last_second_ = 0xFFFFFFFFu;
};

} // namespace tow1::features::field_town
