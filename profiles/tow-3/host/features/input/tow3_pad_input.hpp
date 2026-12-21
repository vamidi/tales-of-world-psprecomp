#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"

#include <cstdint>
#include <vector>

// Pad/analog HLE and deterministic input scripts for Tales of the World:
// Radiant Mythology 3.
//
// The guest reads input through sceCtrlReadBufferPositive. PadInputFeature
// builds SceCtrlData from three sources OR-ed together:
//   1. live keyboard input owned by the window presenter,
//   2. PSPRECOMP_TOW3_PAD_SCRIPT (timed buttons),
//   3. PSPRECOMP_TOW3_PRESS_START (periodic Start+Cross auto-press).
// The analog stick has its own optional script (PSPRECOMP_TOW3_PAD_ANALOG).
namespace tow3::features::pad_input {

class PadInputFeature {
public:
    PadInputFeature(Scheduler &scheduler, const std::uint64_t &present_count);
    PadInputFeature(const PadInputFeature &) = delete;
    PadInputFeature &operator=(const PadInputFeature &) = delete;

    // Installs the sceCtrl NID handlers. Must be called once before run.
    void register_hle(psprecomp::Runtime &runtime);

    // Current PSP button mask in SceCtrlData::Buttons layout.
    std::uint32_t injected_pad_mask(std::uint64_t now_us);

    // Packed SceCtrlData analog fields: LX | LY<<8 | RX<<16 | RY<<24
    // (0x80 is neutral on every axis; Y grows downward).
    std::uint32_t injected_analog(std::uint64_t now_us);

private:
    struct PadEvent {
        std::uint64_t time_us{};
        std::uint32_t mask{};
        std::uint64_t hold_us{250000u};
    };

    struct AnalogEvent {
        std::uint64_t time_us{};
        std::uint32_t lx{0x80u};
        std::uint32_t ly{0x80u};
        std::uint64_t hold_us{250000u};
    };

    void ensure_pad_script_loaded(const char *script_text);
    void ensure_analog_script_loaded(const char *script_text);
    void read_buffer_positive(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx);

    Scheduler &scheduler_;
    const std::uint64_t &present_count_;
    bool pad_script_loaded_ = false;
    std::vector<PadEvent> pad_events_;
    bool analog_script_loaded_ = false;
    std::vector<AnalogEvent> analog_events_;
    std::uint64_t read_diag_count_ = 0u;
};

} // namespace tow3::features::pad_input
