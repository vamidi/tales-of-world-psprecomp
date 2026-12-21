#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <vector>

// Controller input and the "press a button to start the game" feature for
// Tales of the World: Radiant Mythology (tow-1).
//
// What the game does here
// -----------------------
// The guest reads the controller through sceCtrlReadBufferPositive. The HLE
// layer asks this feature for the button mask and writes it into the returned
// SceCtrlData entries, so the emulation does not care whether the buttons came
// from the keyboard, a deterministic script or the unattended auto-start
// helper.
//
// The feature builds the mask from four sources, OR-ed together:
//   1. the live keyboard/pad buttons owned by the window presenter,
//   2. PSPRECOMP_TOW1_PAD_SCRIPT timed button presses,
//   3. a one-shot post-OSK press armed by POST_OSK_BUTTON/POST_OSK_BUTTON_US,
//   4. the PSPRECOMP_TOW1_PRESS_START unattended title-screen sequence.
//
// The movie-skip path also needs live+scripted input without the title auto
// sequence; that is exposed as live_or_scripted_pad_mask().
//
// Guest memory / addresses this feature observes
// ----------------------------------------------
//   0x08DB61D0  pointer to the active title object. It is zero during the
//               opening movie and becomes non-zero once the title state is
//               active. The default TITLE_READY_US threshold (95 s of guest
//               time) matches the end of the opening movie; the pointer is
//               used by the HLE scheduler/vblank diagnostics and by the
//               "movie finished" handoff, not by the auto sequence itself.
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_PAD_SCRIPT
//       Comma-separated timed presses: "time_us:mask[:hold_us],..."
//       time_us and mask accept decimal or 0x-prefixed values. hold_us
//       defaults to 250000 us. An event contributes its mask while
//       time_us <= now_us < time_us + hold_us.
//   PSPRECOMP_TOW1_PRESS_START
//       Enable the unattended title-screen auto sequence.
//   PSPRECOMP_TOW1_PRESS_START_ONLY
//       With PRESS_START: use the Start/Cross "start only" timeline instead
//       of the default Cross-at-1s timeline.
//   PSPRECOMP_TOW1_TITLE_READY_US
//       Guest-time threshold (us) at which the title is treated as ready.
//       Default 95000000 us (95 s).
//   PSPRECOMP_TOW1_MENU_BUTTON
//       Optional PSP button mask repeated every 5 s during the title menu
//       window (20 s..1800 s after the Start timeline, or 30 s..180 s after
//       the default Cross timeline). Suppressed once AUTO_STOP_AFTER_OSK or
//       AUTO_STOP_AT_POST_OSK_PRESENT stops auto input.
//   PSPRECOMP_TOW1_AUTO_STOP_AFTER_OSK
//       Stop the title auto/menu input once the OSK shuts down.
//   PSPRECOMP_TOW1_AUTO_STOP_AT_POST_OSK_PRESENT
//       Stop the title auto/menu input once N frames have been presented
//       after the OSK shutdown.
//   PSPRECOMP_TOW1_POST_OSK_BUTTON / PSPRECOMP_TOW1_POST_OSK_BUTTON_US
//       One button mask (and optional duration, default 2000000 us) held
//       immediately after OSK shutdown.
//   PSPRECOMP_TOW1_POST_OSK_INPUT_MASK / _DELAY / _HOLD
//       Schedule one frame-counted input press after the OSK shutdown.
//   PSPRECOMP_TOW1_POST_OSK_INPUT_SEQUENCE
//       Comma-separated "delay_frames:hold_frames:mask,..." frame-counted
//       presses scheduled after the OSK shutdown.
//
// PSP button bits (SceCtrlData::Buttons layout):
//   0x0001 Select, 0x0008 Start, 0x0010 Up, 0x0020 Right, 0x0040 Down,
//   0x0080 Left, 0x0100 L, 0x0200 R, 0x1000 Triangle, 0x2000 Circle,
//   0x4000 Cross, 0x8000 Square.
//
// The class owns the parsed script tables and the auto-sequence timeline; the
// HLE scheduler supplies guest time through the explicit now_us arguments.
namespace tow1::features::pad_input {

class PadInputFeature {
public:
    PadInputFeature() = default;
    PadInputFeature(const PadInputFeature &) = delete;
    PadInputFeature &operator=(const PadInputFeature &) = delete;

    // Returns the complete PSP button mask for sceCtrlReadBufferPositive:
    // live window buttons | scripted presses | post-OSK press | auto-start.
    // `now_us` is the guest scheduler clock; `post_osk_present_count` is the
    // number of frames presented since the OSK shutdown (used only for the
    // AUTO_STOP_AT_POST_OSK_PRESENT threshold).
    [[nodiscard]] std::uint32_t injected_pad_mask(
        std::uint64_t now_us, std::uint32_t post_osk_present_count);

    // Returns live window buttons | PAD_SCRIPT events only, without any
    // post-OSK or auto-start injection. The intro movie uses this to accept
    // any button as a host-side skip.
    [[nodiscard]] std::uint32_t live_or_scripted_pad_mask(std::uint64_t now_us);

    // Called when sceUtilityOskShutdownStart completes. Arms the post-OSK
    // button hold, parses the POST_OSK_INPUT_* schedules into the window
    // presenter, and checks AUTO_STOP_AFTER_OSK.
    void on_osk_shutdown(std::uint64_t now_us);

private:
    // A timed button press parsed from PSPRECOMP_TOW1_PAD_SCRIPT.
    struct PadEvent {
        std::uint64_t time_us{};        // guest time when the press starts
        std::uint32_t mask{};           // PSP button bits to hold
        std::uint64_t hold_us{250000u}; // how long the bits stay pressed
    };

    // Parse PAD_SCRIPT once on first use; later calls reuse the cached events.
    void ensure_pad_script_loaded(const char *script_text);

    // Returns only the PAD_SCRIPT events active at `now_us`.
    [[nodiscard]] std::uint32_t scripted_pad_mask(std::uint64_t now_us);

    // Applies the PSPRECOMP_TOW1_PRESS_START timeline to `buttons`.
    void apply_press_start(std::uint64_t now_us, std::uint32_t &buttons);

    bool pad_script_loaded_ = false;             // pad_events_ parsed already
    std::vector<PadEvent> pad_events_;           // parsed PAD_SCRIPT events

    // One-shot post-OSK button hold (POST_OSK_BUTTON / _US).
    bool post_osk_input_active_ = false;         // hold currently active
    std::uint64_t post_osk_input_until_us_ = 0u; // guest time the hold ends
    std::uint32_t post_osk_input_mask_ = 0u;     // held PSP button bits

    // True after AUTO_STOP_AFTER_OSK or after the post-OSK present threshold;
    // suppresses MENU_BUTTON repeats and the default auto timeline's menu.
    bool stop_auto_after_osk_ = false;           // disable title menu auto input

    // PRESS_START_ONLY timeline state: armed once TITLE_READY_US is reached.
    bool start_only_seen_ = false;               // title_ready_us reached
    std::uint64_t start_only_seen_us_ = 0u;      // guest time of that moment

    // Default (non ONLY) PRESS_START timeline state: elapsed time is measured
    // from title_seen_us_, the moment TITLE_READY_US was reached.
    bool sequence_armed_ = false;                // timeline started
    std::uint64_t title_seen_us_ = 0u;           // start of default timeline
    bool cross_sent_ = false;                    // initial Cross already passed
};

} // namespace tow1::features::pad_input
