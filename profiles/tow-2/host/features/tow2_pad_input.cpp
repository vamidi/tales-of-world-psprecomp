// Deterministic controller input and the "press Start to begin" feature.
//
// This file owns every way the host can synthesize pad input:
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
#include <vector>

namespace tow2::features::pad_input {
namespace {

// Set by register_overrides(); used by the registered function pointer because
// Runtime::register_function only accepts non-capturing callables.
std::uint64_t (*g_now_us)() = nullptr;

std::uint64_t scheduler_now_us() {
    return g_now_us != nullptr ? g_now_us() : 0u;
}

// Shared menu/field button-state getter override (0x08A61D94).
//
// The game calls its own helper (recomp_unit_0302_entry index 348) to read the
// per-object cached button mask. This trace logs when that mask changes and,
// on the field message window's confirm/start callbacks (0x08968E3C and
// 0x08969234), prints the window state fields used by the dialogue/skit UI.
void input_get_trace(psprecomp::Runtime &runtime,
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

    static std::uint32_t last_mask = 0xFFFFFFFFu;
    const std::uint32_t mask = ctx.gpr[2];
    if (mask != last_mask) {
        std::cerr << "[tow2-input-get] mgr=" << psprecomp::hex32(manager)
                  << " index=" << index
                  << " mask=" << psprecomp::hex32(mask)
                  << " ra=" << psprecomp::hex32(caller)
                  << " t_us=" << scheduler_now_us() << "\n";
        last_mask = mask;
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
                  << " t_us=" << scheduler_now_us() << "\n";
    }
}

} // namespace

std::uint32_t injected_pad_mask(std::uint64_t now_us) {
    // Live input from the presenter (keyboard/gamepad) plus forced overrides.
    std::uint32_t buttons = window_buttons();

    // PSPRECOMP_TOW2_PAD_SCRIPT: comma-separated timed button presses:
    //   "time_us:mask[:hold_us],..."
    // time and mask accept decimal or 0x-prefixed values; hold defaults to
    // 250 ms. An event contributes its mask while
    //   time_us <= now_us < time_us + hold_us.
    if (const char *script_text = tow2::env_value("PSPRECOMP_TOW2_PAD_SCRIPT");
        script_text != nullptr && *script_text != '\0') {
        struct PadEvent {
            std::uint64_t time_us{};   // guest time when the press starts
            std::uint32_t mask{};      // PSP button bits to hold
            std::uint64_t hold_us{250000u}; // how long the bits stay pressed
        };
        static bool loaded = false;
        static std::vector<PadEvent> events;
        if (!loaded) {
            loaded = true;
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
                events.push_back(event);
                while (*cursor != '\0' && *cursor != ',') ++cursor;
            }
        }
        for (const PadEvent &event : events) {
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
    return buttons;
}

std::uint32_t injected_analog(std::uint64_t now_us) {
    // Default neutral left stick: LX = 0x80, LY = 0x80; right stick unused
    // (also 0x80 placeholder bytes, matching the guest's expectation).
    std::uint32_t value = 0x80808080u;
    // PSPRECOMP_TOW2_PAD_ANALOG: "time_us:lx:ly[:hold_us],..." with lx/ly in
    // 0..255 (0x80 center, Y grows downward). Hold defaults to 250 ms.
    const char *script_text = tow2::env_value("PSPRECOMP_TOW2_PAD_ANALOG");
    if (script_text == nullptr || *script_text == '\0') return value;
    struct AnalogEvent {
        std::uint64_t time_us{}; // guest time when the deflection starts
        std::uint32_t lx{0x80u}; // left stick X byte
        std::uint32_t ly{0x80u}; // left stick Y byte
        std::uint64_t hold_us{250000u};
    };
    static bool loaded = false;
    static std::vector<AnalogEvent> events;
    if (!loaded) {
        loaded = true;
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
            events.push_back(event);
            while (*cursor != '\0' && *cursor != ',') ++cursor;
        }
    }
    for (const AnalogEvent &event : events) {
        if (now_us >= event.time_us &&
            now_us < event.time_us + event.hold_us) {
            value = (event.lx & 0xFFu) |
                    ((event.ly & 0xFFu) << 8) |
                    (0x80u << 16) | (0x80u << 24);
        }
    }
    return value;
}

void register_overrides(psprecomp::Runtime &runtime,
                        std::uint64_t (*now_us)()) {
    g_now_us = now_us;
    if (tow2::env_present("PSPRECOMP_TOW2_INPUT_GET_DIAG")) {
        // 0x08A61D94 is the game's shared menu button-state getter; replacing
        // it lets the trace observe the result without the HLE scheduler.
        runtime.register_function(0x08A61D94u, &input_get_trace,
                                  "tow2_input_get_trace");
    }
}

} // namespace tow2::features::pad_input
