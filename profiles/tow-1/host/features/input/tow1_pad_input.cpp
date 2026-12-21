// Controller input and the "press Start to begin" feature for ToW1.
//
// See tow1_pad_input.hpp for the PSP button bits, scripts and environment
// switches. Every input path is expressed in SceCtrlData terms so the HLE
// layer does not need to know where the buttons came from.
#include "tow1_pad_input.hpp"

#include "tow1_env.hpp"
#include "tow1_window.hpp"

#include <cstdint>
#include <cstdlib>
#include <vector>

namespace tow1::features::pad_input {

void PadInputFeature::ensure_pad_script_loaded(const char *script_text) {
    if (pad_script_loaded_) return;
    // Only latch as loaded once we actually have a non-empty script; an unset
    // environment variable must keep returning "no events" without parsing.
    if (script_text == nullptr || *script_text == '\0') return;
    pad_script_loaded_ = true;
    const char *cursor = script_text;
    while (*cursor != '\0') {
        while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
            ++cursor;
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

std::uint32_t PadInputFeature::scripted_pad_mask(std::uint64_t now_us) {
    const char *script_text = tow1::env_value("PSPRECOMP_TOW1_PAD_SCRIPT");
    if (script_text == nullptr || *script_text == '\0') return 0u;
    ensure_pad_script_loaded(script_text);
    std::uint32_t buttons = 0u;
    for (const PadEvent &event : pad_events_) {
        if (now_us >= event.time_us &&
            now_us < event.time_us + event.hold_us) {
            buttons |= event.mask;
        }
    }
    return buttons;
}

std::uint32_t PadInputFeature::live_or_scripted_pad_mask(std::uint64_t now_us) {
    // Live keyboard/gamepad state from the presenter plus any timed script
    // events. This is the input surface the movie-skip check and the title
    // auto-start sequence build on.
    return window_buttons() | scripted_pad_mask(now_us);
}

void PadInputFeature::apply_press_start(std::uint64_t now_us,
                                        std::uint32_t &buttons) {
    // Guest-time threshold at which the title is considered ready. The
    // opening movie runs ~95 s of guest time, so 95000000 us is the default.
    std::uint64_t title_ready_us = 95000000u;
    if (const char *ready_text = tow1::env_value("PSPRECOMP_TOW1_TITLE_READY_US")) {
        title_ready_us = std::strtoull(ready_text, nullptr, 0);
    }
    const bool title_ready = now_us >= title_ready_us;
    const bool start_only =
        tow1::env_present("PSPRECOMP_TOW1_PRESS_START_ONLY");

    if (start_only) {
        // "Start only" timeline: Start is tapped immediately at title-ready
        // and again at 10 s; Cross selects New Game at 15 s; an optional
        // MENU_BUTTON is repeated every 5 s from 20 s until the auto stop
        // threshold turns menu input off.
        if (title_ready && !start_only_seen_) {
            start_only_seen_ = true;
            start_only_seen_us_ = now_us;
        }
        if (!start_only_seen_) return;
        const std::uint64_t elapsed = now_us - start_only_seen_us_;
        if (elapsed < 250000u ||
            (elapsed >= 10000000u && elapsed < 10250000u))
            buttons |= 0x0008u; // Start
        if (elapsed >= 15000000u && elapsed < 15250000u)
            buttons |= 0x4000u; // Cross: New Game
        if (const char *menu = tow1::env_value("PSPRECOMP_TOW1_MENU_BUTTON");
            menu != nullptr && !stop_auto_after_osk_ &&
            elapsed >= 20000000u && elapsed < 1800000000u &&
            (elapsed % 5000000u) < 250000u)
            buttons |= static_cast<std::uint32_t>(
                std::strtoul(menu, nullptr, 0));
        return;
    }

    // Default timeline: wait TITLE_READY_US, tap Cross once at +1 s to leave
    // the title/intro, then optionally repeat MENU_BUTTON every 5 s from
    // 30 s..180 s while auto input is still allowed.
    if (title_ready && !sequence_armed_) {
        sequence_armed_ = true;
        title_seen_us_ = now_us;
    }
    if (sequence_armed_ && !cross_sent_) {
        const std::uint64_t elapsed = now_us - title_seen_us_;
        if (elapsed >= 1000000u && elapsed < 1250000u)
            buttons |= 0x4000u; // Cross: leave the title/intro
        if (elapsed >= 1250000u) cross_sent_ = true;
    }
    if (sequence_armed_ && cross_sent_) {
        const std::uint64_t elapsed = now_us - title_seen_us_;
        if (const char *menu = tow1::env_value("PSPRECOMP_TOW1_MENU_BUTTON");
            menu != nullptr && !stop_auto_after_osk_ &&
            elapsed >= 30000000u && elapsed < 180000000u &&
            (elapsed % 5000000u) < 250000u)
            buttons |= static_cast<std::uint32_t>(
                std::strtoul(menu, nullptr, 0));
    }
}

std::uint32_t PadInputFeature::injected_pad_mask(
    std::uint64_t now_us, std::uint32_t post_osk_present_count) {
    std::uint32_t buttons = live_or_scripted_pad_mask(now_us);

    // One-shot post-OSK hold: keeps the armed button pressed until the guest
    // clock passes post_osk_input_until_us_.
    if (post_osk_input_active_) {
        if (now_us < post_osk_input_until_us_) {
            buttons |= post_osk_input_mask_;
        } else {
            post_osk_input_active_ = false;
        }
    }

    // Once enough frames have been presented after the OSK, stop the title
    // auto/menu repeats so unattended scripts do not keep pressing buttons
    // during gameplay.
    if (!stop_auto_after_osk_) {
        if (const char *stop_text = tow1::env_value(
                "PSPRECOMP_TOW1_AUTO_STOP_AT_POST_OSK_PRESENT");
            stop_text != nullptr && *stop_text != '\0') {
            const std::uint32_t threshold = static_cast<std::uint32_t>(
                std::strtoul(stop_text, nullptr, 0));
            if (threshold != 0u && post_osk_present_count >= threshold) {
                stop_auto_after_osk_ = true;
            }
        }
    }

    if (tow1::env_present("PSPRECOMP_TOW1_PRESS_START")) {
        apply_press_start(now_us, buttons);
    }
    return buttons;
}

void PadInputFeature::on_osk_shutdown(std::uint64_t now_us) {
    if (tow1::env_present("PSPRECOMP_TOW1_AUTO_STOP_AFTER_OSK"))
        stop_auto_after_osk_ = true;

    // One-shot button hold starting immediately after OSK shutdown. The
    // default duration is 2 s of guest time.
    if (const char *button_text =
            tow1::env_value("PSPRECOMP_TOW1_POST_OSK_BUTTON")) {
        post_osk_input_mask_ = static_cast<std::uint32_t>(
            std::strtoul(button_text, nullptr, 0));
        std::uint64_t duration_us = 2000000u;
        if (const char *duration_text =
                tow1::env_value("PSPRECOMP_TOW1_POST_OSK_BUTTON_US")) {
            duration_us = std::strtoull(duration_text, nullptr, 0);
        }
        if (post_osk_input_mask_ != 0u && duration_us != 0u) {
            post_osk_input_active_ = true;
            post_osk_input_until_us_ = now_us + duration_us;
        }
    }

    // Frame-counted press scheduled relative to the presenter's current
    // present counter: delay_frames after now, held for hold_frames.
    if (const char *input_text =
            tow1::env_value("PSPRECOMP_TOW1_POST_OSK_INPUT_MASK")) {
        const std::uint32_t mask = static_cast<std::uint32_t>(
            std::strtoul(input_text, nullptr, 0));
        std::uint32_t delay_frames = 0u;
        std::uint32_t hold_frames = 60u;
        if (const char *delay_text =
                tow1::env_value("PSPRECOMP_TOW1_POST_OSK_INPUT_DELAY"))
            delay_frames = static_cast<std::uint32_t>(
                std::strtoul(delay_text, nullptr, 0));
        if (const char *hold_text =
                tow1::env_value("PSPRECOMP_TOW1_POST_OSK_INPUT_HOLD"))
            hold_frames = static_cast<std::uint32_t>(
                std::strtoul(hold_text, nullptr, 0));
        window_schedule_post_osk_input(mask, delay_frames, hold_frames);
    }

    // Comma-separated frame sequences: "delay_frames:hold_frames:mask,...".
    if (const char *sequence =
            tow1::env_value("PSPRECOMP_TOW1_POST_OSK_INPUT_SEQUENCE")) {
        const char *cursor = sequence;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ') ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long long delay_frames =
                std::strtoull(cursor, &end, 0);
            if (end == cursor || *end != ':') break;
            cursor = end + 1;
            const unsigned long long hold_frames =
                std::strtoull(cursor, &end, 0);
            if (end == cursor || *end != ':') break;
            cursor = end + 1;
            const unsigned long long mask = std::strtoull(cursor, &end, 0);
            if (end == cursor) break;
            cursor = end;
            window_schedule_post_osk_input(
                static_cast<std::uint32_t>(mask),
                static_cast<std::uint32_t>(delay_frames),
                static_cast<std::uint32_t>(hold_frames));
        }
    }
}

} // namespace tow1::features::pad_input
