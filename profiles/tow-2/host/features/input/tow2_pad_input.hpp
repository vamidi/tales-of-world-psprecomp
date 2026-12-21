#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <vector>

// Pad/analog injection and the "press a button to start" feature for Tales of
// the World 2.
//
// The game reads input through sceCtrlReadBufferPositive. PadInputFeature
// builds the returned SceCtrlData from four sources, OR-ed together:
//   1. the live keyboard/gamepad buttons owned by the window presenter,
//   2. an optional deterministic pad script (PSPRECOMP_TOW2_PAD_SCRIPT),
//   3. the periodic Start+Cross auto-press helper (PSPRECOMP_TOW2_PRESS_START),
//   4. dialog auto-advance Circle pulses requested by other features
//      (set_dialog_auto_advance), used to drive the game's own text-window
//      advance path without writing guest state directly.
// The analog stick has its own optional script (PSPRECOMP_TOW2_PAD_ANALOG).
//
// The class owns the parsed script tables; the HLE scheduler supplies guest
// time through the explicit now_us arguments. Keeping this in its own feature
// class means the title screen can be driven to "press Start to begin" without
// touching the controller HLE contract or using file-global mutable state.
namespace tow2::features::pad_input {

class PadInputFeature {
public:
    PadInputFeature() = default;
    PadInputFeature(const PadInputFeature &) = delete;
    PadInputFeature &operator=(const PadInputFeature &) = delete;

    // Returns the current PSP button mask (SceCtrlData::Buttons layout):
    //   0x0001 Select, 0x0008 Start, 0x0010 Up, 0x0020 Right, 0x0040 Down,
    //   0x0080 Left, 0x0100 L, 0x0200 R, 0x1000 Triangle, 0x2000 Circle,
    //   0x4000 Cross, 0x8000 Square.
    // `now_us` is the guest scheduler clock used to evaluate scripted holds and
    // the periodic Start+Cross press.
    std::uint32_t injected_pad_mask(std::uint64_t now_us);

    // Returns the packed SceCtrlData analog fields for the left stick:
    // bits 0-7 = LX, bits 8-15 = LY, bits 16-23 = unused right X = 0x80,
    // bits 24-31 = unused right Y = 0x80. 0x80 is neutral on both axes; Y
    // grows downward (0x00 is up, 0xFF is down).
    std::uint32_t injected_analog(std::uint64_t now_us);

    // Periodic dialog auto-advance: while enabled, injected_pad_mask emits
    // short Circle pulses separated by gaps so the guest's own text-window
    // advance path runs (reveal fast-forward, sound stop and dialog close).
    void set_dialog_auto_advance(bool enabled);

    // Installs the diagnostic override at 0x08A61D94 (the shared menu
    // button-state getter) when PSPRECOMP_TOW2_INPUT_GET_DIAG is set.
    // `now_us` supplies guest time for the trace timestamps.
    void register_overrides(psprecomp::Runtime &runtime,
                            std::uint64_t (*now_us)());

private:
    // A timed button press parsed from PSPRECOMP_TOW2_PAD_SCRIPT:
    // "time_us:mask[:hold_us],..."
    struct PadEvent {
        std::uint64_t time_us{};        // guest time when the press starts
        std::uint32_t mask{};           // PSP button bits to hold
        std::uint64_t hold_us{250000u}; // how long the bits stay pressed
    };

    // A timed stick deflection parsed from PSPRECOMP_TOW2_PAD_ANALOG:
    // "time_us:lx:ly[:hold_us],..." (lx/ly 0..255, 0x80 center).
    struct AnalogEvent {
        std::uint64_t time_us{};        // guest time when deflection starts
        std::uint32_t lx{0x80u};        // left stick X byte
        std::uint32_t ly{0x80u};        // left stick Y byte
        std::uint64_t hold_us{250000u}; // how long the deflection lasts
    };

    // Parse the scripts once on first use; later calls reuse the cached events.
    void ensure_pad_script_loaded(const char *script_text);
    void ensure_analog_script_loaded(const char *script_text);

    // Shared menu/field button-state getter trace (0x08A61D94). The raw
    // function pointer required by Runtime::register_function goes through the
    // static trampoline below, which forwards to the active instance.
    void input_get_trace(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx);
    static void input_get_trace_entry(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx);

    std::uint64_t (*now_us_)() = nullptr; // guest clock for trace timestamps
    bool pad_script_loaded_ = false;      // pad_events_ parsed already
    std::vector<PadEvent> pad_events_;    // parsed PAD_SCRIPT events
    bool analog_script_loaded_ = false;   // analog_events_ parsed already
    std::vector<AnalogEvent> analog_events_; // parsed PAD_ANALOG events
    std::uint32_t last_input_mask_{0xFFFFFFFFu}; // last logged button mask
    bool dialog_auto_advance_{false};            // Circle pulses while a dialog waits
    static PadInputFeature *s_active_;    // instance serving override calls
};

} // namespace tow2::features::pad_input
