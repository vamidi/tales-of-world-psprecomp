// Nintendo Switch presenter backend: a 2x blit of the PSP framebuffer into the
// libnx linear framebuffer, plus PadState input mapped to sceCtrl bits.
//
// The guest renders at 480x272 through the software GE rasterizer; 2x keeps the
// copy integer and leaves black bars on a 1280x720 window (160 px sides,
// 88 px top/bottom).  Hardware scaling can replace this once the port is stable.
#include "tow3_presenter.hpp"
#include "nx_platform.hpp"

#if defined(__SWITCH__)

#include <switch.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace tow3::presenter {
namespace {

constexpr std::uint32_t kSrcWidth = 480u;
constexpr std::uint32_t kSrcHeight = 272u;
constexpr std::uint32_t kScale = 2u;
constexpr std::uint32_t kDstWidth = kSrcWidth * kScale;   // 960
constexpr std::uint32_t kDstHeight = kSrcHeight * kScale; // 544

Framebuffer g_framebuffer{};
PadState g_pad{};
std::atomic<std::uint32_t> g_buttons{0u};
bool g_created = false;
std::uint32_t g_offset_x = 0u;
std::uint32_t g_offset_y = 0u;
std::uint32_t g_window_width = 1280u;
std::uint32_t g_window_height = 720u;

void choose_geometry() {
    const AppletOperationMode mode = appletGetOperationMode();
    g_window_width = mode == AppletOperationMode_Console ? 1920u : 1280u;
    g_window_height = mode == AppletOperationMode_Console ? 1080u : 720u;
    g_offset_x = (g_window_width - kDstWidth) / 2u;
    g_offset_y = (g_window_height - kDstHeight) / 2u;
}

void clear_bars(std::uint32_t *pixels, std::uint32_t stride_pixels) {
    const auto clear_span = [pixels, stride_pixels](std::uint32_t top,
                                                    std::uint32_t bottom,
                                                    std::uint32_t left,
                                                    std::uint32_t right) {
        for (std::uint32_t y = top; y < bottom; ++y) {
            std::uint32_t *row = pixels + static_cast<std::size_t>(y) * stride_pixels;
            std::memset(row + left, 0, static_cast<std::size_t>(right - left) * 4u);
        }
    };
    // Top and bottom bars span the full width; the side bars cover only the
    // rows the scaled frame occupies.
    clear_span(0u, g_offset_y, 0u, g_window_width);
    clear_span(g_offset_y + kDstHeight, g_window_height, 0u, g_window_width);
    clear_span(g_offset_y, g_offset_y + kDstHeight, 0u, g_offset_x);
    clear_span(g_offset_y, g_offset_y + kDstHeight, g_offset_x + kDstWidth,
               g_window_width);
}

std::uint32_t to_rgba_word(std::uint32_t argb) {
    // The neutral layer produces 0xAARRGGBB; PixelFormat_RGBA_8888 wants R,G,B,A
    // bytes, i.e. the little-endian word 0xAABBGGRR.
    return (argb & 0xFF00FF00u) | ((argb & 0x00FF0000u) >> 16u) |
           ((argb & 0x000000FFu) << 16u);
}

} // namespace

bool start() {
    choose_geometry();
    padInitializeDefault(&g_pad);
    const Result created = framebufferCreate(
        &g_framebuffer, nwindowGetDefault(), g_window_width, g_window_height,
        PIXEL_FORMAT_RGBA_8888, 2);
    if (R_FAILED(created)) {
        std::fprintf(stderr, "[tow3-nx] framebufferCreate(%ux%u RGBA8) failed: 0x%08X\n",
                     g_window_width, g_window_height, created);
        return false;
    }
    const Result linear = framebufferMakeLinear(&g_framebuffer);
    if (R_FAILED(linear)) {
        std::fprintf(stderr, "[tow3-nx] framebufferMakeLinear failed: 0x%08X\n", linear);
        framebufferClose(&g_framebuffer);
        return false;
    }
    std::fprintf(stderr, "[tow3-nx] framebuffer %ux%u ready (mode=%d)\n",
                 g_window_width, g_window_height,
                 static_cast<int>(appletGetOperationMode()));
    g_created = true;
    return true;
}

void pump() {
    if (!nx::applet_alive()) nx::exit_now(0);
    padUpdate(&g_pad);
    const u64 held = padGetButtons(&g_pad);
    std::uint32_t mask = 0u;
    if (held & HidNpadButton_B) mask |= 0x4000u;      // Cross
    if (held & HidNpadButton_A) mask |= 0x2000u;      // Circle
    if (held & HidNpadButton_X) mask |= 0x1000u;      // Triangle
    if (held & HidNpadButton_Y) mask |= 0x8000u;      // Square
    if (held & HidNpadButton_Plus) mask |= 0x0008u;   // Start
    if (held & HidNpadButton_Minus) mask |= 0x0001u;  // Select
    if (held & HidNpadButton_L) mask |= 0x0100u;
    if (held & HidNpadButton_R) mask |= 0x0200u;
    if (held & HidNpadButton_AnyUp) mask |= 0x0010u;
    if (held & HidNpadButton_AnyRight) mask |= 0x0020u;
    if (held & HidNpadButton_AnyDown) mask |= 0x0040u;
    if (held & HidNpadButton_AnyLeft) mask |= 0x0080u;
    g_buttons.store(mask);
}

void submit(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height) {
    if (!g_created || rgba == nullptr || width != kSrcWidth || height != kSrcHeight)
        return;
    u32 stride_bytes = 0u;
    auto *framebuffer = static_cast<std::uint32_t *>(
        framebufferBegin(&g_framebuffer, &stride_bytes));
    if (framebuffer == nullptr) {
        std::fprintf(stderr, "[tow3-nx] framebufferBegin returned null\n");
        return;
    }
    static unsigned presents = 0u;
    static auto window_start = std::chrono::steady_clock::now();
    if ((presents++ % 30u) == 0u) {
        const auto now = std::chrono::steady_clock::now();
        const double seconds =
            std::chrono::duration<double>(now - window_start).count();
        if (seconds > 0.0) {
            std::fprintf(stderr, "[tow3-nx] present=%u guest_fps=%.1f stride=%u\n",
                         presents, 30.0 / seconds, stride_bytes);
        }
        window_start = now;
    }
    const std::uint32_t stride_pixels = stride_bytes / 4u;
    clear_bars(framebuffer, stride_pixels);
    for (std::uint32_t y = 0u; y < kSrcHeight; ++y) {
        const std::uint32_t *source = rgba + static_cast<std::size_t>(y) * kSrcWidth;
        std::uint32_t *row0 =
            framebuffer + static_cast<std::size_t>(g_offset_y + y * kScale) * stride_pixels +
            g_offset_x;
        std::uint32_t *row1 = row0 + stride_pixels;
        for (std::uint32_t x = 0u; x < kSrcWidth; ++x) {
            const std::uint32_t pixel = to_rgba_word(source[x]);
            row0[x * kScale] = pixel;
            row0[x * kScale + 1u] = pixel;
            row1[x * kScale] = pixel;
            row1[x * kScale + 1u] = pixel;
        }
    }
    framebufferEnd(&g_framebuffer);
}

std::uint32_t buttons() {
    return g_buttons.load();
}

void shutdown() {
    if (g_created) {
        framebufferClose(&g_framebuffer);
        g_created = false;
    }
}

} // namespace tow3::presenter

#endif
