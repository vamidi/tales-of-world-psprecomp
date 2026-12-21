#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow2_scheduler.hpp"

#include <cstddef>
#include <cstdint>

// Character-creation (charmake) feature for Tales of the World: Radiant
// Mythology 2.
//
// After the title screen starts the next scene, the game opens a multi-megabyte
// character-creation archive and shows short intro text dialogs while the
// archive read lands. This feature owns the host-side model and diagnostics for
// that phase:
//
//   * the raw-archive-read completion flag (a device read of at least
//     2,000,000 bytes marks the charmake archive as loaded),
//   * the wait-pump override at 0x08A703D8 (generated unit 0310 entry 42),
//     which runs the real guest pump and, while the text dialog wait loop is
//     active and the archive has landed, enables periodic synthetic Circle
//     presses on the pad feature. The game's own text-window advance path then
//     reveals the text, stops the dialog sound and clears wait-object+3168,
//   * the character-object capture from the confirm allocation at 0x08A76974
//     (generated unit 0313 entry 86): a 25520-byte allocation result is kept
//     as the player character object for the field model,
//   * optional trace overrides for the load-state query (0x08A6FEC0), sound
//     helper (0x08A4ADF8) and open helper (0x08A599C0).
//
// Guest state observed by the diagnostics
// ---------------------------------------
//   wait object +3168 (0x0C60)  text-dialog wait flag (nonzero while open)
//   wait object +3180/+3184/+3188  reveal index/counter/string queue
//   menu object +0..+0x14       menu state words (diagnostic only)
//   menu object +0x6394         menu cursor word (diagnostic only)
//   manager +0x1C               charmake state word logged by WAIT_TRACE
//   0x08D4F6DC / 0x08D4F6D0     guest button/pad words logged by MENU_DIAG
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW2_CHARMAKE_WAIT=1       disable the pump override and dialog
//                                        auto-advance model
//   PSPRECOMP_TOW2_CHARMAKE_COMPLETE=1   force the auto-advance model while
//                                        CHARMAKE_WAIT is also set
//   PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE=1 enable the extra wait/sound/open
//                                        trace overrides (also registers the
//                                        pump)
//   PSPRECOMP_TOW2_MENU_DIAG=1           log menu button/field changes
//   PSPRECOMP_TOW2_FIELD_CONTROL=1       register the character allocation
//                                        capture and enable the field control
//                                        model (which consumes the object)
//
// The class owns one state instance; override callbacks are raw function
// pointers, so the static entry trampolines forward to the active instance.
namespace tow2::features::pad_input {
class PadInputFeature;
}

namespace tow2::features::character_creation {

class CharacterCreationFeature {
public:
    CharacterCreationFeature(Scheduler &scheduler,
                             pad_input::PadInputFeature &pad_input);
    CharacterCreationFeature(const CharacterCreationFeature &) = delete;
    CharacterCreationFeature &operator=(const CharacterCreationFeature &) = delete;

    // Called from the raw device read path with the number of bytes read.
    // Marks the charmake archive loaded when bytes >= 2,000,000.
    void note_archive_read(std::size_t bytes);

    // True once the charmake archive read has completed.
    bool archive_loaded() const;

    // The 25520-byte character object captured from the confirm allocation,
    // or 0 until it has been allocated.
    std::uint32_t character_object() const;

    // Installs the charmake overrides according to the environment gates
    // above. Must be called from register_overrides after the generated
    // function registry exists.
    void register_overrides(psprecomp::Runtime &runtime);

private:
    // Raw-function-pointer trampolines required by Runtime::register_function.
    static void wait_pump_entry(psprecomp::Runtime &runtime,
                                psprecomp::AllegrexContext &ctx);
    static void wait_state_entry(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);
    static void sound_trace_entry(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx);
    static void open_trace_entry(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);
    static void character_alloc_entry(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx);

    // Instance implementations of the overrides.
    void wait_pump(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void wait_state(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void sound_trace(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void open_trace(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void character_alloc(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    Scheduler &scheduler_;
    pad_input::PadInputFeature &pad_input_;
    bool archive_loaded_ = false;       // 2 MB raw archive read completed
    std::uint32_t dialog_object_ = 0u;  // wait object whose dialog uses auto-advance
    std::uint32_t character_object_ = 0u; // 25520-byte player object
    // Diagnostic state moved out of function-local statics into the feature.
    std::uint64_t pump_seen_ = 0u;
    std::uint32_t menu_last_buttons_ = 0xFFFFFFFFu;
    std::uint32_t ui_last_state_ = 0xFFFFFFFFu;
    std::uint64_t state_seen_ = 0u;
    static CharacterCreationFeature *s_active_;
};

} // namespace tow2::features::character_creation
