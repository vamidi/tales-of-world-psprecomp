// Nintendo Switch presenter backend.
//
// The guest renders at 480x272.  The libnx framebuffer is created at that same
// size, so framebufferCreate() sets the VI window to 480x272 and Horizon scales
// the layer to the display (1280x720 handheld, 1920x1080 docked).  That fills
// the screen without the old CPU 2x blit and without any letterbox bars.
#include "tow1_presenter.hpp"
#include "nx_platform.hpp"

#if defined(__SWITCH__)

#include <switch.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

namespace tow1::presenter {
namespace {

constexpr std::uint32_t kWidth = 480u;
constexpr std::uint32_t kHeight = 272u;

Framebuffer g_framebuffer{};
PadState g_pad{};
std::atomic<std::uint32_t> g_buttons{0u};
bool g_created = false;

std::uint32_t to_rgba_word(std::uint32_t argb) {
    // load_pixel produces 0xAARRGGBB; PixelFormat_RGBA_8888 wants R,G,B,A bytes,
    // i.e. the little-endian word 0xAABBGGRR.
    return (argb & 0xFF00FF00u) | ((argb & 0x00FF0000u) >> 16u) |
           ((argb & 0x000000FFu) << 16u);
}

} // namespace

bool start() {
    padInitializeDefault(&g_pad);
    // framebufferCreate() also calls nwindowSetDimensions(), so the VI layer is
    // 480x272 and the compositor upscales it to the full display.
    const Result created = framebufferCreate(
        &g_framebuffer, nwindowGetDefault(), kWidth, kHeight,
        PIXEL_FORMAT_RGBA_8888, 2);
    if (R_FAILED(created)) {
        std::fprintf(stderr, "[tow1-nx] framebufferCreate(%ux%u RGBA8) failed: 0x%08X\n",
                     kWidth, kHeight, created);
        return false;
    }
    const Result linear = framebufferMakeLinear(&g_framebuffer);
    if (R_FAILED(linear)) {
        std::fprintf(stderr, "[tow1-nx] framebufferMakeLinear failed: 0x%08X\n", linear);
        framebufferClose(&g_framebuffer);
        return false;
    }
    std::fprintf(stderr,
                 "[tow1-nx] framebuffer %ux%u ready (VI scales to display, mode=%d)\n",
                 kWidth, kHeight, static_cast<int>(appletGetOperationMode()));
    std::fprintf(stderr, "[tow1-nx] applet type=%d cores=%u\n",
                 static_cast<int>(appletGetAppletType()),
                 std::thread::hardware_concurrency());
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
    if (!g_created || rgba == nullptr || width != kWidth || height != kHeight)
        return;
    u32 stride_bytes = 0u;
    auto *framebuffer = static_cast<std::uint32_t *>(
        framebufferBegin(&g_framebuffer, &stride_bytes));
    if (framebuffer == nullptr) {
        std::fprintf(stderr, "[tow1-nx] framebufferBegin returned null\n");
        return;
    }
    static unsigned presents = 0u;
    static auto window_start = std::chrono::steady_clock::now();
    if ((presents++ % 30u) == 0u) {
        const auto now = std::chrono::steady_clock::now();
        const double seconds =
            std::chrono::duration<double>(now - window_start).count();
        if (seconds > 0.0) {
            std::fprintf(stderr, "[tow1-nx] present=%u guest_fps=%.1f stride=%u\n",
                         presents, 30.0 / seconds, stride_bytes);
        }
        window_start = now;
    }
    const std::uint32_t stride_pixels = stride_bytes / 4u;
    for (std::uint32_t y = 0u; y < kHeight; ++y) {
        const std::uint32_t *source = rgba + static_cast<std::size_t>(y) * kWidth;
        std::uint32_t *target = framebuffer + static_cast<std::size_t>(y) * stride_pixels;
        for (std::uint32_t x = 0u; x < kWidth; ++x)
            target[x] = to_rgba_word(source[x]);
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

} // namespace tow1::presenter

#endif
