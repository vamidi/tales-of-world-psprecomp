// Nintendo Switch implementation of the host glyph rasterizer (sceLibFont HLE).
// Uses FreeType against the console's shared system font, so Latin and CJK text
// both render without shipping a font file.
#include "tow3_hostfont.hpp"

#if defined(__SWITCH__)

#include <switch.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace tow3 {
namespace {

FT_Library g_library = nullptr;
FT_Face g_face = nullptr;
int g_height = 0;
bool g_pl_initialized = false;

bool load_face() {
    if (g_face != nullptr) return true;
    if (g_library == nullptr && FT_Init_FreeType(&g_library) != 0) {
        g_library = nullptr;
        return false;
    }

    // Optional override on the SD card, then the shared system font.
    if (FT_New_Face(g_library, "sdmc:/switch/tow3/font.ttf", 0, &g_face) == 0)
        return true;

    if (!g_pl_initialized) {
        if (R_SUCCEEDED(plInitialize(PlServiceType_User))) g_pl_initialized = true;
    }
    if (!g_pl_initialized) return false;
    PlFontData font{};
    if (R_FAILED(plGetSharedFontByType(&font, PlSharedFontType_Standard)))
        return false;
    if (font.address == nullptr || font.size == 0u) return false;
    if (FT_New_Memory_Face(g_library, static_cast<const FT_Byte *>(font.address),
                           static_cast<FT_Long>(font.size), 0, &g_face) != 0) {
        g_face = nullptr;
        return false;
    }
    return true;
}

} // namespace

bool rasterize_host_glyph(unsigned int code, int pixel_height, HostGlyph &glyph) {
    if (code > 0x10FFFFu) code = '?';
    if (!load_face()) return false;
    if (g_height != pixel_height) {
        if (FT_Set_Pixel_Sizes(g_face, 0, static_cast<FT_UInt>(pixel_height)) != 0)
            return false;
        g_height = pixel_height;
    }

    FT_UInt index = FT_Get_Char_Index(g_face, static_cast<FT_ULong>(code));
    if (index == 0u) index = FT_Get_Char_Index(g_face, '?');
    if (index == 0u) return false;
    if (FT_Load_Glyph(g_face, index,
                      FT_LOAD_RENDER | FT_LOAD_TARGET_MONO) != 0) {
        return false;
    }

    const FT_GlyphSlot slot = g_face->glyph;
    const FT_Bitmap &bitmap = slot->bitmap;
    glyph.width = static_cast<int>(bitmap.width);
    glyph.height = static_cast<int>(bitmap.rows);
    glyph.left = slot->bitmap_left;
    glyph.top = slot->bitmap_top;
    glyph.advance = static_cast<int>(slot->advance.x >> 6);
    if (glyph.advance <= 0) glyph.advance = pixel_height / 2;
    if (glyph.width <= 0 || glyph.height <= 0) {
        glyph.width = glyph.height = 0;
        return true;
    }

    glyph.pixels.assign(
        static_cast<std::size_t>(glyph.width) * glyph.height, 0u);
    const int pitch = static_cast<int>(bitmap.pitch);
    for (int y = 0; y < glyph.height; ++y) {
        const std::uint8_t *row = bitmap.buffer + y * pitch;
        for (int x = 0; x < glyph.width; ++x) {
            bool set = false;
            if (bitmap.pixel_mode == FT_PIXEL_MODE_MONO) {
                // FreeType keeps GDI's MSB-first bit order for mono bitmaps.
                set = ((row[x / 8] >> (7 - (x & 7))) & 1u) != 0u;
            } else if (bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
                set = row[x] >= 0x80u;
            }
            glyph.pixels[static_cast<std::size_t>(y) * glyph.width + x] =
                set ? 0xFFu : 0x00u;
        }
    }
    return true;
}

} // namespace tow3

#else

namespace tow3 {
bool rasterize_host_glyph(unsigned int, int, HostGlyph &glyph) {
    glyph.width = glyph.height = 0;
    return false;
}
} // namespace tow3

#endif
