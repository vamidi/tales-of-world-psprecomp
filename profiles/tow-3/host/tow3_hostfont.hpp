#pragma once

#include <cstdint>
#include <vector>

// Host glyph rasterizer used by the sceLibFont HLE.  The guest expects 1-bit
// coverage masks with 26.6 metrics; each platform provides the closest match:
// GDI on Windows, FreeType (shared system font) on Switch.
namespace tow3 {

struct HostGlyph {
    int width = 0;
    int height = 0;
    int left = 0;
    int top = 0;
    int advance = 0;
    std::vector<std::uint8_t> pixels; // width*height, 0 or 255
};

bool rasterize_host_glyph(unsigned int code, int pixel_height, HostGlyph &glyph);

} // namespace tow3
