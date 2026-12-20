#include "tow1_window.hpp"
#include "tow1_env.hpp"
#include "features/tow1_field_town.hpp"
#include "tow1_presenter.hpp"
#include "psprecomp/common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Platform-neutral presenter/frame-capture logic for ToW1.
//
// `window_present` receives the guest framebuffer (480x272, format 3 = ABGR8888
// 32-bit or one of the 16-bit modes), converts it to host 0xAARRGGBB pixels,
// optionally holds the last non-black frame (the title/menu scenes alternate a
// drawn buffer with a cleared one), and forwards the image to the platform
// presenter (`presenter::submit` on Win32, framebuffer on Switch). Present
// pacing models a 59.94 Hz vblank (16683 us) when VSYNC is not "0".
//
// Environment knobs (all read through tow1_env.hpp):
//   PSPRECOMP_TOW1_NO_WINDOW / PSPRECOMP_TOW1_SCALE
//       Disable the visible presenter or set its Win32 integer scale (1..8).
//   PSPRECOMP_TOW1_NO_FRAME_HOLD=1
//       Do not repeat the last visible frame over an all-black present.
//   PSPRECOMP_TOW1_VSYNC=0
//       Disable the 16.683 ms present pacing sleep (headless fast runs).
//   Frame observers for the field/town feature (AUTO_GUILD menu detection and
//   SCENE_DIAG task/scene diagnostics) run after the frame is converted.
//   PSPRECOMP_TOW1_FRAME_DIAG=1
//       Log present address/stride/format and non-black pixel count/sample.
//   PSPRECOMP_TOW1_FRAME_DUMP=<path> (+ _AT, _ALL, _FROM, _TO, _NUMBERED,
//       _EXIT_AFTER_FRAME_DUMP)
//       Dump PPM frames at the selected present(s).
//   PSPRECOMP_TOW1_POST_OSK_FRAME=<path> (+ _DELAY, _RANGE_START, _RANGE_END,
//       _RANGE_STEP, _EXIT)
//       Capture the first frame after OSK shutdown or a present-offset range.
namespace tow1 {
namespace {

constexpr std::uint32_t kWidth = 480u;
constexpr std::uint32_t kHeight = 272u;

std::atomic<bool> g_enabled{true};
std::atomic<std::uint32_t> g_override_buttons{0u};
std::mutex g_mutex;
std::vector<std::uint32_t> g_frame;
bool g_have_frame = false;
std::atomic<bool> g_post_osk_capture_armed{false};
std::string g_post_osk_capture_path;
std::uint32_t g_post_osk_capture_delay = 0u;
std::uint32_t g_post_osk_capture_base = 0u;
std::uint32_t g_post_osk_range_start = 0u;
std::uint32_t g_post_osk_range_end = 0u;
std::uint32_t g_post_osk_range_step = 0u;
std::uint32_t g_present_count = 0u;
std::uint32_t g_post_osk_present_base = 0u;
struct ScheduledInput {
    std::uint32_t start{};
    std::uint32_t end{};
    std::uint32_t mask{};
};
std::vector<ScheduledInput> g_scheduled_inputs;

// Converts one guest pixel to host RGBA words (0xAARRGGBB).  This is used by
// every platform, so it stays outside the presenter backends.
std::uint32_t load_pixel(const psprecomp::GuestMemory &memory, std::uint32_t address,
                         std::uint32_t format) {
    switch (format) {
    case 3u: {
        const std::uint32_t p = memory.load32(address);
        // PSP 8888 framebuffer is stored as A B G R in memory.
        return (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16u) | ((p & 0x000000FFu) << 16u);
    }
    case 0u: {
        const std::uint32_t p = memory.load16(address);
        const std::uint32_t r = (p >> 11u) & 0x1Fu;
        const std::uint32_t g = (p >> 5u) & 0x3Fu;
        const std::uint32_t b = p & 0x1Fu;
        return 0xFF000000u | ((r * 255u / 31u) << 16u) |
               ((g * 255u / 63u) << 8u) | (b * 255u / 31u);
    }
    case 1u: {
        const std::uint32_t p = memory.load16(address);
        const std::uint32_t r = (p >> 10u) & 0x1Fu;
        const std::uint32_t g = (p >> 5u) & 0x1Fu;
        const std::uint32_t b = p & 0x1Fu;
        return 0xFF000000u | ((r * 255u / 31u) << 16u) |
               ((g * 255u / 31u) << 8u) | (b * 255u / 31u);
    }
    default: {
        const std::uint32_t p = memory.load16(address);
        const std::uint32_t r = (p >> 8u) & 0xFu;
        const std::uint32_t g = (p >> 4u) & 0xFu;
        const std::uint32_t b = p & 0xFu;
        return 0xFF000000u | ((r * 17u) << 16u) | ((g * 17u) << 8u) | (b * 17u);
    }
    }
}

} // namespace

void window_start() {
    if (const char *disabled = tow1::env_value("PSPRECOMP_TOW1_NO_WINDOW");
        disabled != nullptr && *disabled != '\0') {
        g_enabled.store(false);
        return;
    }
    if (!presenter::start()) g_enabled.store(false);
}

void window_present(const psprecomp::GuestMemory &memory, std::uint32_t address,
                    std::uint32_t stride, std::uint32_t format) {
    if (address == 0u || stride == 0u) return;
    const std::uint32_t bytes_per_pixel = format == 3u ? 4u : 2u;
    if (!memory.contains(address, static_cast<std::size_t>(stride) * kHeight * bytes_per_pixel))
        return;
    ++g_present_count;
    std::vector<std::uint32_t> frame(kWidth * kHeight, 0xFF000000u);
    // 8888 is the movie/field format and the dominant case: convert a whole
    // row from a raw guest pointer instead of one bounds-checked load per pixel.
    const std::uint8_t *raw = format == 3u
        ? memory.raw_pointer(address, static_cast<std::size_t>(stride) * kHeight * 4u)
        : nullptr;
    if (raw != nullptr) {
        for (std::uint32_t y = 0u; y < kHeight; ++y) {
            const std::uint8_t *source_row =
                raw + static_cast<std::size_t>(y) * stride * 4u;
            std::uint32_t *target_row = frame.data() + static_cast<std::size_t>(y) * kWidth;
            for (std::uint32_t x = 0u; x < kWidth; ++x) {
                std::uint32_t pixel = 0u;
                std::memcpy(&pixel, source_row + static_cast<std::size_t>(x) * 4u,
                            sizeof(pixel));
                target_row[x] = (pixel & 0xFF00FF00u) |
                                ((pixel & 0x00FF0000u) >> 16u) |
                                ((pixel & 0x000000FFu) << 16u);
            }
        }
    } else {
        for (std::uint32_t y = 0u; y < kHeight; ++y) {
            const std::uint32_t row = address + y * stride * bytes_per_pixel;
            for (std::uint32_t x = 0u; x < kWidth; ++x) {
                frame[static_cast<std::size_t>(y) * kWidth + x] =
                    load_pixel(memory, row + x * bytes_per_pixel, format);
            }
        }
    }

    // The title/menu scenes alternate a drawn buffer with a cleared one. Hold
    // the last visible frame so a static title does not flicker.
    static const bool hold_last_frame =
        !tow1::env_present("PSPRECOMP_TOW1_NO_FRAME_HOLD");
    static std::vector<std::uint32_t> last_visible_frame;
    bool has_visible = false;
    for (const std::uint32_t pixel : frame) {
        if ((pixel & 0x00FFFFFFu) != 0u) { has_visible = true; break; }
    }
    if (hold_last_frame) {
        if (has_visible) {
            last_visible_frame = frame;
        } else if (!last_visible_frame.empty()) {
            frame = last_visible_frame;
        }
    }

    // Field/town frame observers: AUTO_GUILD menu detection and SCENE_DIAG
    // task/scene state logging are owned by FieldTownFeature.
    features::field_town::FieldTownFeature::instance().observe_present_frame(
        frame, g_present_count);
    features::field_town::FieldTownFeature::instance().observe_scene_state(
        memory, g_present_count);

    if (tow1::env_present("PSPRECOMP_TOW1_FRAME_DIAG")) {
        std::uint64_t non_black = 0u;
        std::uint32_t sample = 0u;
        for (const std::uint32_t pixel : frame) {
            if ((pixel & 0x00FFFFFFu) != 0u) {
                if (non_black == 0u) sample = pixel;
                ++non_black;
            }
        }
        std::cerr << "[tow1-frame] address=" << psprecomp::hex32(address)
                  << " stride=" << stride << " format=" << format
                  << " non_black=" << non_black << " sample="
                  << psprecomp::hex32(sample) << "\n";
    }

    if (const char *dump_path = tow1::env_value("PSPRECOMP_TOW1_FRAME_DUMP");
        dump_path != nullptr && *dump_path != '\0') {
        // Copy the path: later environment lookups reuse the borrowed buffer.
        const std::string dump_path_text = dump_path;
        static std::uint32_t dump_count = 0u;
        std::uint32_t dump_at = 0u;
        const char *at_text = tow1::env_value("PSPRECOMP_TOW1_FRAME_DUMP_AT");
        const bool has_at = at_text != nullptr;
        if (at_text != nullptr)
            dump_at = static_cast<std::uint32_t>(std::strtoul(at_text, nullptr, 0));
        const bool dump_all = tow1::env_present("PSPRECOMP_TOW1_FRAME_DUMP_ALL");
        std::uint32_t dump_from = 0u;
        std::uint32_t dump_to = 0xFFFFFFFFu;
        bool has_range = false;
        if (const char *from_text = tow1::env_value("PSPRECOMP_TOW1_FRAME_DUMP_FROM")) {
            dump_from = static_cast<std::uint32_t>(std::strtoul(from_text, nullptr, 0));
            has_range = true;
        }
        if (const char *to_text = tow1::env_value("PSPRECOMP_TOW1_FRAME_DUMP_TO")) {
            dump_to = static_cast<std::uint32_t>(std::strtoul(to_text, nullptr, 0));
            has_range = true;
        }
        const bool in_range = has_range && dump_count >= dump_from && dump_count <= dump_to;
        if (dump_all || (has_at && dump_count == dump_at) || in_range) {
            std::string out_path = dump_path_text;
            if (tow1::env_present("PSPRECOMP_TOW1_FRAME_DUMP_NUMBERED"))
                out_path += "." + std::to_string(dump_count) + ".ppm";
            std::ofstream out(out_path, std::ios::binary);
            if (out) {
                out << "P6\n" << kWidth << ' ' << kHeight << "\n255\n";
                for (const std::uint32_t pixel : frame) {
                    const char rgb[3] = {
                        static_cast<char>((pixel >> 16u) & 0xFFu),
                        static_cast<char>((pixel >> 8u) & 0xFFu),
                        static_cast<char>(pixel & 0xFFu)};
                    out.write(rgb, 3);
                }
            }
            // std::exit does not run the ofstream destructor, so close the
            // file explicitly or the last frame is written truncated.
            out.close();
            if (tow1::env_present("PSPRECOMP_TOW1_EXIT_AFTER_FRAME_DUMP"))
                std::exit(0);
        }
        ++dump_count;
    }

    if (g_post_osk_capture_armed.load() && g_post_osk_range_end != 0u) {
        const std::uint32_t offset = g_present_count - g_post_osk_capture_base;
        if (offset >= g_post_osk_range_start && offset <= g_post_osk_range_end &&
            ((offset - g_post_osk_range_start) % g_post_osk_range_step) == 0u) {
            const std::string path = g_post_osk_capture_path + "." +
                std::to_string(offset) + ".ppm";
            std::ofstream out(path, std::ios::binary);
            if (out) {
                out << "P6\n" << kWidth << ' ' << kHeight << "\n255\n";
                for (const std::uint32_t pixel : frame) {
                    const char rgb[3] = {
                        static_cast<char>((pixel >> 16u) & 0xFFu),
                        static_cast<char>((pixel >> 8u) & 0xFFu),
                        static_cast<char>(pixel & 0xFFu)};
                    out.write(rgb, 3);
                }
                std::cerr << "[tow1-frame] post-OSK range capture \""
                          << path << "\"\n";
            }
        }
        if (offset >= g_post_osk_range_end) {
            g_post_osk_capture_armed.store(false);
            if (tow1::env_present("PSPRECOMP_TOW1_POST_OSK_EXIT"))
                std::exit(0);
        }
    } else if (g_post_osk_capture_armed.load() &&
               g_post_osk_capture_delay != 0u) {
        --g_post_osk_capture_delay;
    } else if (g_post_osk_capture_armed.load() &&
               g_post_osk_capture_delay == 0u &&
               g_post_osk_capture_armed.exchange(false)) {
        std::ofstream out(g_post_osk_capture_path, std::ios::binary);
        if (out) {
            out << "P6\n" << kWidth << ' ' << kHeight << "\n255\n";
            for (const std::uint32_t pixel : frame) {
                const char rgb[3] = {
                    static_cast<char>((pixel >> 16u) & 0xFFu),
                    static_cast<char>((pixel >> 8u) & 0xFFu),
                    static_cast<char>(pixel & 0xFFu)};
                out.write(rgb, 3);
            }
            std::cerr << "[tow1-frame] post-OSK capture \""
                      << g_post_osk_capture_path << "\"\n";
        }
        if (tow1::env_present("PSPRECOMP_TOW1_POST_OSK_EXIT"))
            std::exit(0);
    }

    if (g_enabled.load()) presenter::pump();
    // Pace presents even when the presenter is disabled (headless runs).
    // Without this the guest spins through display presents while the movie
    // decoder is still gated on wall-clock time, so present-count schedules
    // (FORCE_TOWN_AT_PRESENT, capture ranges) fire long before the scene they
    // are meant to target.
    const char *vsync = tow1::env_value("PSPRECOMP_TOW1_VSYNC");
    if (vsync == nullptr || std::strcmp(vsync, "0") != 0) {
        using clock = std::chrono::steady_clock;
        static clock::time_point next_present = clock::now();
        constexpr auto frame_time = std::chrono::microseconds(16683);
        const clock::time_point now = clock::now();
        if (now < next_present) std::this_thread::sleep_until(next_present);
        next_present += frame_time;
        if (next_present < now) next_present = now + frame_time;
    }
    if (!g_enabled.load()) return;
    presenter::submit(frame.data(), kWidth, kHeight);
    {
        std::lock_guard lock(g_mutex);
        g_frame = std::move(frame);
        g_have_frame = true;
    }
}

void window_arm_post_osk_capture(const char *path) {
    if (path == nullptr || *path == '\0') return;
    g_post_osk_capture_path = path;
    g_post_osk_capture_delay = 0u;
    g_post_osk_capture_base = g_present_count;
    g_post_osk_range_start = 0u;
    g_post_osk_range_end = 0u;
    g_post_osk_range_step = 0u;
    if (const char *delay_text =
            tow1::env_value("PSPRECOMP_TOW1_POST_OSK_FRAME_DELAY")) {
        g_post_osk_capture_delay = static_cast<std::uint32_t>(
            std::strtoul(delay_text, nullptr, 0));
    }
    if (const char *start_text =
            tow1::env_value("PSPRECOMP_TOW1_POST_OSK_FRAME_RANGE_START")) {
        g_post_osk_range_start = static_cast<std::uint32_t>(
            std::strtoul(start_text, nullptr, 0));
        if (const char *end_text =
                tow1::env_value("PSPRECOMP_TOW1_POST_OSK_FRAME_RANGE_END"))
            g_post_osk_range_end = static_cast<std::uint32_t>(
                std::strtoul(end_text, nullptr, 0));
        if (const char *step_text =
                tow1::env_value("PSPRECOMP_TOW1_POST_OSK_FRAME_RANGE_STEP"))
            g_post_osk_range_step = static_cast<std::uint32_t>(
                std::strtoul(step_text, nullptr, 0));
        if (g_post_osk_range_step == 0u) g_post_osk_range_step = 1u;
    }
    g_post_osk_capture_armed.store(true);
}

void window_mark_post_osk() {
    g_post_osk_present_base = g_present_count;
}

bool window_post_osk_armed() {
    return g_post_osk_present_base != 0u;
}

std::uint32_t window_post_osk_present_count() {
    return g_present_count >= g_post_osk_present_base
        ? g_present_count - g_post_osk_present_base : 0u;
}

void window_schedule_present_input(std::uint32_t mask,
                                   std::uint32_t delay_frames,
                                   std::uint32_t hold_frames) {
    if (mask == 0u || hold_frames == 0u) return;
    ScheduledInput input;
    input.start = g_present_count + delay_frames;
    input.end = input.start + hold_frames;
    input.mask = mask;
    g_scheduled_inputs.push_back(input);
}

void window_schedule_post_osk_input(std::uint32_t mask,
                                    std::uint32_t delay_frames,
                                    std::uint32_t hold_frames) {
    window_schedule_present_input(mask, delay_frames, hold_frames);
}

void window_shutdown() {
    presenter::shutdown();
}

void window_set_override_buttons(std::uint32_t mask) {
    g_override_buttons.store(mask);
}

std::uint32_t window_buttons() {
    std::uint32_t buttons =
        presenter::buttons() | g_override_buttons.load();
    for (const ScheduledInput &input : g_scheduled_inputs) {
        if (g_present_count >= input.start && g_present_count < input.end)
            buttons |= input.mask;
    }
    return buttons;
}

} // namespace tow1
