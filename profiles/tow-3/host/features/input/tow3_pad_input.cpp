#include "tow3_pad_input.hpp"

#include "tow3_env.hpp"
#include "tow3_window.hpp"
#include "psprecomp/common.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>

namespace tow3::features::pad_input {

PadInputFeature::PadInputFeature(Scheduler &scheduler,
                                 const std::uint64_t &present_count)
    : scheduler_(scheduler), present_count_(present_count) {}

void PadInputFeature::register_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceCtrl", 0x1F4011E6u, // sceCtrlSetSamplingMode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceCtrl", 0x1F803938u, // sceCtrlReadBufferPositive
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            read_buffer_positive(rt, ctx);
        });
}

void PadInputFeature::ensure_pad_script_loaded(const char *script_text) {
    if (pad_script_loaded_) return;
    pad_script_loaded_ = true;
    const char *cursor = script_text;
    while (*cursor != '\0') {
        while (*cursor == ',' || *cursor == ' ' || *cursor == '\n') ++cursor;
        if (*cursor == '\0') break;
        char *end = nullptr;
        const unsigned long long time_value = std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        if (*cursor != ':') break;
        ++cursor;
        const unsigned long long mask_value = std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        PadEvent event;
        event.time_us = time_value;
        event.mask = static_cast<std::uint32_t>(mask_value);
        if (*cursor == ':') {
            ++cursor;
            const unsigned long long hold_value = std::strtoull(cursor, &end, 0);
            if (end != cursor && hold_value != 0u) event.hold_us = hold_value;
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
        while (*cursor == ',' || *cursor == ' ' || *cursor == '\n') ++cursor;
        if (*cursor == '\0') break;
        char *end = nullptr;
        const unsigned long long time_value = std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        if (*cursor != ':') break;
        ++cursor;
        const unsigned long long lx_value = std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        if (*cursor != ':') break;
        ++cursor;
        const unsigned long long ly_value = std::strtoull(cursor, &end, 0);
        if (end == cursor) break;
        cursor = end;
        AnalogEvent event;
        event.time_us = time_value;
        event.lx = static_cast<std::uint32_t>(lx_value);
        event.ly = static_cast<std::uint32_t>(ly_value);
        if (*cursor == ':') {
            ++cursor;
            const unsigned long long hold_value = std::strtoull(cursor, &end, 0);
            if (end != cursor && hold_value != 0u) event.hold_us = hold_value;
            cursor = end;
        }
        analog_events_.push_back(event);
        while (*cursor != '\0' && *cursor != ',') ++cursor;
    }
}

std::uint32_t PadInputFeature::injected_pad_mask(std::uint64_t now_us) {
    std::uint32_t buttons = window_buttons();
    if (const char *script_text = tow3::env_value("PSPRECOMP_TOW3_PAD_SCRIPT");
        script_text != nullptr && *script_text != '\0') {
        ensure_pad_script_loaded(script_text);
        for (const PadEvent &event : pad_events_) {
            if (now_us >= event.time_us && now_us < event.time_us + event.hold_us)
                buttons |= event.mask;
        }
    }
    if (tow3::env_present("PSPRECOMP_TOW3_PRESS_START")) {
        if ((now_us % 2'000'000u) < 250'000u) buttons |= 0x4008u;
    }
    return buttons;
}

std::uint32_t PadInputFeature::injected_analog(std::uint64_t now_us) {
    std::uint32_t value = 0x80808080u;
    const char *script_text = tow3::env_value("PSPRECOMP_TOW3_PAD_ANALOG");
    if (script_text == nullptr || *script_text == '\0') return value;
    ensure_analog_script_loaded(script_text);
    for (const AnalogEvent &event : analog_events_) {
        if (now_us >= event.time_us && now_us < event.time_us + event.hold_us) {
            value = (event.lx & 0xFFu) | ((event.ly & 0xFFu) << 8u) |
                    (0x80u << 16u) | (0x80u << 24u);
        }
    }
    return value;
}

void PadInputFeature::read_buffer_positive(psprecomp::Runtime &runtime,
                                           psprecomp::AllegrexContext &ctx) {
    const std::uint32_t buffer = ctx.gpr[4];
    const std::uint32_t count = ctx.gpr[5];
    if (buffer == 0u || count == 0u ||
        !runtime.memory().contains(buffer, static_cast<std::size_t>(count) * 16u)) {
        ctx.set_gpr(2, 0u);
        return;
    }
    const std::uint64_t now_us = scheduler_.now_us();
    const std::uint32_t buttons = injected_pad_mask(now_us);
    const std::uint32_t analog = injected_analog(now_us);
    if (tow3::env_present("PSPRECOMP_TOW3_CTRL_DIAG")) {
        ++read_diag_count_;
        if (read_diag_count_ <= 16u || read_diag_count_ % 600u == 0u ||
            buttons != 0u) {
            static std::uint64_t logged = 0u;
            if (logged++ < 240u) {
                std::cerr << "[tow3-ctrl] reads=" << read_diag_count_
                          << " frame=" << present_count_
                          << " wframe=" << tow3::window_present_count()
                          << " t_us=" << now_us
                          << " buttons=" << psprecomp::hex32(buttons)
                          << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
            }
        }
    }
    for (std::uint32_t index = 0u; index < count; ++index) {
        const std::uint32_t at = buffer + index * 16u;
        runtime.memory().zero(at, 16u);
        runtime.memory().store32(at, static_cast<std::uint32_t>(now_us));
        runtime.memory().store32(at + 4u, buttons);
        runtime.memory().store32(at + 8u, analog);
        runtime.memory().store32(at + 12u, 0u);
    }
    ctx.set_gpr(2, count);
}

} // namespace tow3::features::pad_input
