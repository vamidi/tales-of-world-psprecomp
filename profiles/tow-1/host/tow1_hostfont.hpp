#pragma once

#include <cstdint>
#include <vector>

// Host glyph rasterizer used by the sceLibFont HLE.  The guest expects 1-bit
// coverage masks with 26.6 metrics; each platform provides the closest match:
// GDI on Windows, FreeType (shared system font) on Switch.
namespace tow1 {

// One rasterized glyph in host raster order. `left`/`top` are the glyph
// bearing from the pen origin, `advance` is the horizontal pen step in pixels,
// and `pixels` is width*height coverage bytes (0 or 255).
struct HostGlyph {
    int width = 0;                    // bitmap width in pixels
    int height = 0;                   // bitmap height in pixels
    int left = 0;                     // x offset from pen origin
    int top = 0;                      // y offset from pen origin
    int advance = 0;                  // horizontal pen advance in pixels
    std::vector<std::uint8_t> pixels; // width*height, 0 or 255
};

bool rasterize_host_glyph(unsigned int code, int pixel_height, HostGlyph &glyph);

} // namespace tow1
