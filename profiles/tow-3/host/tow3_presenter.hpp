#pragma once

#include <cstdint>

// Internal platform boundary for the ToW3 presenter.  Everything above this
// line -- frame decoding, dumps, input overrides, vsync -- is platform neutral;
// only a backend (Win32 window, libnx framebuffer) implements these hooks.
namespace tow3::presenter {

// Creates the display.  Returns false when the backend cannot present (the
// guest keeps running headless; frame dumps still work).
bool start();

// Polls platform input/applet events.  Called once per presented frame.
void pump();

// Copies one 480x272 RGBA frame (0xAARRGGBB words) to the display.
void submit(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height);

// Live pad bits, using sceCtrl's button mask layout.
std::uint32_t buttons();

void shutdown();

} // namespace tow3::presenter
