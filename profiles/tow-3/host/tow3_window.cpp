// Platform-neutral framebuffer/present layer for the ToW3 host.
//
// Responsibilities:
//   * convert guest PSP framebuffer formats (8888, 5650, 5551, 4444) into
//     host 0xAARRGGBB pixels,
//   * hand frames to the platform presenter (Win32 window / Switch fb),
//   * pace presentation to ~59.94 Hz (16683 us per frame) unless
//     PSPRECOMP_TOW3_VSYNC=0,
//   * debug hooks: PSPRECOMP_TOW3_NO_WINDOW, FRAME_DIAG, FRAME_DUMP* (PPM).
#include "tow3_window.hpp"
#include "tow3_presenter.hpp"
#include "tow3_env.hpp"

#include "psprecomp/common.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace tow3 {
namespace {

constexpr std::uint32_t kWidth = 480u;
constexpr std::uint32_t kHeight = 272u;

std::atomic<bool> g_enabled{true};
std::atomic<std::uint32_t> g_override_buttons{0u};
std::uint32_t g_present_count = 0u;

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
        // PSP 5650 stores BGR565 (red in the low bits), matching the GE
        // pack16/unpack16 order.
        const std::uint32_t p = memory.load16(address);
        const std::uint32_t r = p & 0x1Fu;
        const std::uint32_t g = (p >> 5u) & 0x3Fu;
        const std::uint32_t b = (p >> 11u) & 0x1Fu;
        return 0xFF000000u | ((r * 255u / 31u) << 16u) |
               ((g * 255u / 63u) << 8u) | (b * 255u / 31u);
    }
    case 1u: {
        // PSP 5551: R bits 0-4, G bits 5-9, B bits 10-14, A bit 15.
        const std::uint32_t p = memory.load16(address);
        const std::uint32_t r = p & 0x1Fu;
        const std::uint32_t g = (p >> 5u) & 0x1Fu;
        const std::uint32_t b = (p >> 10u) & 0x1Fu;
        return 0xFF000000u | ((r * 255u / 31u) << 16u) |
               ((g * 255u / 31u) << 8u) | (b * 255u / 31u);
    }
    default: {
        // PSP 4444: R nibble 0, G nibble 4, B nibble 8, A nibble 12.
        const std::uint32_t p = memory.load16(address);
        const std::uint32_t r = p & 0xFu;
        const std::uint32_t g = (p >> 4u) & 0xFu;
        const std::uint32_t b = (p >> 8u) & 0xFu;
        return 0xFF000000u | ((r * 17u) << 16u) | ((g * 17u) << 8u) | (b * 17u);
    }
    }
}

void write_ppm(const std::string &path, const std::vector<std::uint32_t> &frame) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return;
    out << "P6\n" << kWidth << ' ' << kHeight << "\n255\n";
    for (const std::uint32_t pixel : frame) {
        const char rgb[3] = {
            static_cast<char>((pixel >> 16u) & 0xFFu),
            static_cast<char>((pixel >> 8u) & 0xFFu),
            static_cast<char>(pixel & 0xFFu)};
        out.write(rgb, 3);
    }
}

} // namespace

void window_start() {
    if (const char *disabled = tow3::env_value("PSPRECOMP_TOW3_NO_WINDOW");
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
    for (std::uint32_t y = 0u; y < kHeight; ++y) {
        const std::uint32_t row = address + y * stride * bytes_per_pixel;
        for (std::uint32_t x = 0u; x < kWidth; ++x) {
            frame[static_cast<std::size_t>(y) * kWidth + x] =
                load_pixel(memory, row + x * bytes_per_pixel, format);
        }
    }

    if (tow3::env_present("PSPRECOMP_TOW3_FRAME_DIAG")) {
        std::uint64_t non_black = 0u;
        std::uint32_t sample = 0u;
        for (const std::uint32_t pixel : frame) {
            if ((pixel & 0x00FFFFFFu) != 0u) {
                if (non_black == 0u) sample = pixel;
                ++non_black;
            }
        }
        std::cerr << "[tow3-frame] address=" << psprecomp::hex32(address)
                  << " stride=" << stride << " format=" << format
                  << " non_black=" << non_black << " sample="
                  << psprecomp::hex32(sample) << "\n";
    }

    if (const char *dump_path = tow3::env_value("PSPRECOMP_TOW3_FRAME_DUMP");
        dump_path != nullptr && *dump_path != '\0') {
        static std::uint32_t dump_count = 0u;
        std::uint32_t dump_at = 0u;
        if (const char *at_text = tow3::env_value("PSPRECOMP_TOW3_FRAME_DUMP_AT"))
            dump_at = static_cast<std::uint32_t>(std::strtoul(at_text, nullptr, 0));
        std::uint32_t dump_every = 0u;
        if (const char *every_text = tow3::env_value("PSPRECOMP_TOW3_FRAME_DUMP_EVERY"))
            dump_every = static_cast<std::uint32_t>(std::strtoul(every_text, nullptr, 0));
        const bool dump_all = tow3::env_present("PSPRECOMP_TOW3_FRAME_DUMP_ALL");
        std::uint32_t dump_from = 0u;
        if (const char *from_text = tow3::env_value("PSPRECOMP_TOW3_FRAME_DUMP_FROM"))
            dump_from = static_cast<std::uint32_t>(std::strtoul(from_text, nullptr, 0));
        std::uint32_t dump_to = 0xFFFFFFFFu;
        if (const char *to_text = tow3::env_value("PSPRECOMP_TOW3_FRAME_DUMP_TO"))
            dump_to = static_cast<std::uint32_t>(std::strtoul(to_text, nullptr, 0));
        const bool in_range = dump_count >= dump_from && dump_count <= dump_to;
        const bool dump_sequence =
            dump_every != 0u && dump_count % dump_every == 0u && in_range;
        if (dump_all || (dump_count == dump_at && in_range) || dump_sequence) {
            std::string target = dump_path;
            if (dump_sequence && !dump_all) {
                const auto dot = target.find_last_of('.');
                const std::string index = "-" + std::to_string(dump_count);
                if (dot == std::string::npos) target += index;
                else target.insert(dot, index);
            }
            write_ppm(target, frame);
        }
        ++dump_count;
    }

    if (!g_enabled.load()) return;
    presenter::pump();
    if (!tow3::env_present("PSPRECOMP_TOW3_VSYNC") ||
        std::strcmp(tow3::env_value("PSPRECOMP_TOW3_VSYNC"), "0") != 0) {
        using clock = std::chrono::steady_clock;
        static clock::time_point next_present = clock::now();
        constexpr auto frame_time = std::chrono::microseconds(16683);
        const clock::time_point now = clock::now();
        if (now < next_present) std::this_thread::sleep_until(next_present);
        next_present += frame_time;
        if (next_present < now) next_present = now + frame_time;
    }
    presenter::submit(frame.data(), kWidth, kHeight);
}

void window_shutdown() {
    presenter::shutdown();
}

std::uint32_t window_set_override_buttons(std::uint32_t mask) {
    return g_override_buttons.exchange(mask);
}

std::uint32_t window_present_count() {
    return g_present_count;
}

std::uint32_t window_buttons() {
    return presenter::buttons() | g_override_buttons.load();
}

} // namespace tow3
