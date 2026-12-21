// Deterministic controller input and the "press Start to begin" feature.
//
// PadInputFeature owns every way the host can synthesize pad input:
//   * PSPRECOMP_TOW2_PAD_SCRIPT  - timed button script
//   * PSPRECOMP_TOW2_PRESS_START - periodic Start+Cross auto-press
//   * PSPRECOMP_TOW2_PAD_ANALOG  - timed analog-stick script
// plus the optional PSPRECOMP_TOW2_INPUT_GET_DIAG trace of the engine's shared
// menu button-state getter (0x08A61D94).
//
// All input is expressed in PSP SceCtrlData terms so the HLE layer does not
// need to know whether the buttons came from a keyboard, a script or the
// auto-press helper.
#include "tow2_pad_input.hpp"

#include "tow2_env.hpp"
#include "tow2_window.hpp"

#include "generated_units.hpp"
#include "psprecomp/common.hpp"

#include <cstdlib>
#include <cstdint>
#include <iostream>

namespace tow2::features::pad_input {

PadInputFeature *PadInputFeature::s_active_ = nullptr;

void PadInputFeature::ensure_pad_script_loaded(const char *script_text) {
    if (pad_script_loaded_) return;
    pad_script_loaded_ = true;
    const char *cursor = script_text;
    while (*cursor != '\0') {
        while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
            ++cursor;
        if (*cursor == '\0') break;
        char *end = nullptr;
        const unsigned long long time_value =
            std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        if (*cursor != ':') break;
        ++cursor;
        const unsigned long long mask_value =
            std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        PadEvent event;
        event.time_us = time_value;
        event.mask = static_cast<std::uint32_t>(mask_value);
        if (*cursor == ':') {
            ++cursor;
            const unsigned long long hold_value =
                std::strtoull(cursor, &end, 0);
            if (end != cursor && hold_value != 0u)
                event.hold_us = hold_value;
            cursor = end;
        }
        pad_events_.push_back(event);
        while (*cursor != '\0' && *cursor != ',') ++cursor;
    }
}

void PadInputFeature::ensure_analog_script_loaded(const char *script_text) {
    if (analog_script_loaded_) return;
    analog_script_loaded_ = true;
    const char *cursor = script_text;
    while (*cursor != '\0') {
        while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
            ++cursor;
        if (*cursor == '\0') break;
        char *end = nullptr;
        const unsigned long long time_value =
            std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        if (*cursor != ':') break;
        ++cursor;
        const unsigned long long lx_value =
            std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        if (*cursor != ':') break;
        ++cursor;
        const unsigned long long ly_value =
            std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        AnalogEvent event;
        event.time_us = time_value;
        event.lx = static_cast<std::uint32_t>(lx_value);
        event.ly = static_cast<std::uint32_t>(ly_value);
        if (*cursor == ':') {
            ++cursor;
            const unsigned long long hold_value =
                std::strtoull(cursor, &end, 0);
            if (end != cursor && hold_value != 0u)
                event.hold_us = hold_value;
            cursor = end;
        }
        analog_events_.push_back(event);
        while (*cursor != '\0' && *cursor != ',') ++cursor;
    }
}

void PadInputFeature::input_get_trace(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx) {
    // Caller arguments: a0 = input manager object, a1 = pad index.
    const std::uint32_t manager = ctx.gpr[4];
    const std::uint32_t index = ctx.gpr[5];
    // Values saved by the caller before the call: ra = return address,
    // s0 ($16) = the caller's UI/field object.
    const std::uint32_t caller = ctx.gpr[31];
    const std::uint32_t caller_object = ctx.gpr[16];
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0302_entry(runtime, ctx, 348u, view);

    const std::uint64_t now_us = now_us_ != nullptr ? now_us_() : 0u;
    const std::uint32_t mask = ctx.gpr[2];
    if (mask != last_input_mask_) {
        std::cerr << "[tow2-input-get] mgr=" << psprecomp::hex32(manager)
                  << " index=" << index
                  << " mask=" << psprecomp::hex32(mask)
                  << " ra=" << psprecomp::hex32(caller)
                  << " t_us=" << now_us << "\n";
        last_input_mask_ = mask;
    }

    // Field message-window diagnostics: when the dialogue window receives
    // Start+Circle (0x2008 = Start 0x0008 | Circle 0x2000) from either of its
    // confirm callbacks, log the observed UI state fields at fixed offsets
    // from the field UI object (s0).
    if ((caller == 0x08968E3Cu || caller == 0x08969234u) &&
        (mask & 0x2008u) != 0u) {
        const std::uint32_t object = caller_object;
        std::uint32_t fields[8]{};
        if (object != 0u) {
            // Observed field UI state offsets from the dialogue window object:
            //   276 (0x114), 292 (0x124), 304 (0x130), 328 (0x148),
            //   1796 (0x704) are word fields; 301 (0x12D), 308 (0x134),
            //   1953 (0x7A1) are byte flags (masked to their low byte).
            // These are diagnostic probes used to identify the skit/dialogue
            // state machine; they are not read by the emulation itself.
            static constexpr std::uint32_t offsets[8] = {
                276u, 292u, 301u, 304u, 308u, 328u, 1796u, 1953u};
            for (std::uint32_t i = 0u; i < 8u; ++i) {
                const std::uint32_t address = object + offsets[i];
                if (runtime.memory().contains(address, 4u))
                    fields[i] = runtime.memory().load32(address);
            }
        }
        std::cerr << "[tow2-field-ui] mask=" << psprecomp::hex32(mask)
                  << " obj=" << psprecomp::hex32(object)
                  << " +276=" << psprecomp::hex32(fields[0])
                  << " +292=" << psprecomp::hex32(fields[1])
                  << " +301=" << psprecomp::hex32(fields[2] & 0xFFu)
                  << " +304=" << psprecomp::hex32(fields[3])
                  << " +308=" << psprecomp::hex32(fields[4] & 0xFFu)
                  << " +328=" << psprecomp::hex32(fields[5])
                  << " +1796=" << psprecomp::hex32(fields[6])
                  << " +1953=" << psprecomp::hex32(fields[7] & 0xFFu)
                  << " t_us=" << now_us << "\n";
    }
}

void PadInputFeature::input_get_trace_entry(psprecomp::Runtime &runtime,
                                             psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->input_get_trace(runtime, ctx);
}

std::uint32_t PadInputFeature::injected_pad_mask(std::uint64_t now_us) {
    // Live input from the presenter (keyboard/gamepad) plus forced overrides.
    std::uint32_t buttons = window_buttons();

    // PSPRECOMP_TOW2_PAD_SCRIPT: comma-separated timed button presses:
    //   "time_us:mask[:hold_us],..."
    // time and mask accept decimal or 0x-prefixed values; hold defaults to
    // 250 ms. An event contributes its mask while
    //   time_us <= now_us < time_us + hold_us.
    if (const char *script_text = tow2::env_value("PSPRECOMP_TOW2_PAD_SCRIPT");
        script_text != nullptr && *script_text != '\0') {
        ensure_pad_script_loaded(script_text);
        for (const PadEvent &event : pad_events_) {
            if (now_us >= event.time_us &&
                now_us < event.time_us + event.hold_us)
                buttons |= event.mask;
        }
    }

    // PSPRECOMP_TOW2_PRESS_START: unattended "press Start to begin" helper.
    // Every 2 seconds of guest time it holds Start+Cross (0x0008 | 0x4000 =
    // 0x4008) for 250 ms so the title screen advances to character creation
    // without a human at the keyboard.
    if (tow2::env_present("PSPRECOMP_TOW2_PRESS_START")) {
        if ((now_us % 2000000u) < 250000u) buttons |= 0x4008u;
    }

    if (dialog_auto_advance_) {
        // Stateless 40 ms on / 40 ms off pulse derived from guest time. The
        // guest polls the pad about once per frame, so every dialog sees fresh
        // Circle press edges while the button is held and released across
        // consecutive frames, regardless of when the gate is toggled.
        constexpr std::uint64_t kPeriodUs = 80000u;
        constexpr std::uint64_t kHoldUs = 40000u;
        constexpr std::uint32_t kCircleMask = 0x2000u;
        if ((now_us % kPeriodUs) < kHoldUs) buttons |= kCircleMask;
    }
    return buttons;
}

void PadInputFeature::set_dialog_auto_advance(bool enabled) {
    dialog_auto_advance_ = enabled;
}

std::uint32_t PadInputFeature::injected_analog(std::uint64_t now_us) {
    // Default neutral left stick: LX = 0x80, LY = 0x80; right stick unused
    // (also 0x80 placeholder bytes, matching the guest's expectation).
    std::uint32_t value = 0x80808080u;
    // PSPRECOMP_TOW2_PAD_ANALOG: "time_us:lx:ly[:hold_us],..." with lx/ly in
    // 0..255 (0x80 center, Y grows downward). Hold defaults to 250 ms.
    const char *script_text = tow2::env_value("PSPRECOMP_TOW2_PAD_ANALOG");
    if (script_text == nullptr || *script_text == '\0') return value;
    ensure_analog_script_loaded(script_text);
    for (const AnalogEvent &event : analog_events_) {
        if (now_us >= event.time_us &&
            now_us < event.time_us + event.hold_us) {
            value = (event.lx & 0xFFu) |
                    ((event.ly & 0xFFu) << 8) |
                    (0x80u << 16) | (0x80u << 24);
        }
    }
    return value;
}

void PadInputFeature::register_overrides(psprecomp::Runtime &runtime,
                                         std::uint64_t (*now_us)()) {
    now_us_ = now_us;
    if (tow2::env_present("PSPRECOMP_TOW2_INPUT_GET_DIAG")) {
        // 0x08A61D94 is the game's shared menu button-state getter; replacing
        // it lets the trace observe the result without the HLE scheduler.
        s_active_ = this;
        runtime.register_function(0x08A61D94u,
                                  &PadInputFeature::input_get_trace_entry,
                                  "tow2_input_get_trace");
    }
}

} // namespace tow2::features::pad_input
