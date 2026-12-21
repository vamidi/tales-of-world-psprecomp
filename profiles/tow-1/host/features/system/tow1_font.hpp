#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>

// sceLibFont HLE feature for ToW1.
//
// What this module owns
// ---------------------
// The guest-visible sceLibFont imports backed by the host glyph rasterizer
// (tow1_hostfont.hpp: GDI on Windows, FreeType on Switch):
//   * font library/handle tokens (kFontLibHandle 0x08801000, kFontHandle
//     0x08801100) and the current pixel height chosen by
//     sceFontFindOptimumFont (default 16, clamped 6..48);
//   * SceFontInfo construction (264 bytes) and SceFontCharacterData metrics
//     (26.6 fixed point) for sceFontGetFontInfo / sceFontGetCharInfo;
//   * glyph image rasterization into guest 4-bit or 8-bit glyph images
//     (sceFontGetCharGlyphImage / shadow / clip variants), with the horizontal
//     subpixel x fraction blend and buffer bounds checks;
//   * font list/style descriptors (168 bytes, style name "Host Sans") and
//     memory size (0x4000) for font list/index queries;
//   * the LibFont error-pointer convention: a0/a1/etc error output receives 0
//     on success and invalid pointers return 0x80000108.
//
// Guest memory this feature writes
// --------------------------------
//   SceFontInfo (264 bytes): maxFixed +0, maxFloat +40, maxWidth +80,
//     maxHeight +82, characters +84, subCharacters +88, fontStyle +92,
//     depth +260.
//   SceFontCharacterData (60 bytes): width/height/left/top words +0..+12,
//     metrics at +16..+52 in 26.6 fixed point.
//   Glyph image descriptor (24 bytes): format +0 (0=4-bit,2=8-bit), x +4,
//     y +8 (26.6), buffer width +12, height +14, bytes per line +16, data
//     base +20. The glyph pixels are alpha-blended into the guest image.
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_LIBFONT_DIAG=1
//       Log font new/open/optimum/info/glyph/image details.
//   PSPRECOMP_TOW1_FONT_GLYPH_DUMP=<path>
//       Dump the first rasterized glyph as binary PGM (P5) to <path>.
namespace tow1::features::font {

class LibFontFeature {
public:
    LibFontFeature() = default;
    LibFontFeature(const LibFontFeature &) = delete;
    LibFontFeature &operator=(const LibFontFeature &) = delete;

    // Registers all sceLibFont NID handlers. Must be called once before run().
    void register_hle(psprecomp::Runtime &runtime);

private:
    [[nodiscard]] static bool diag_enabled();

    void font_new_lib(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx);
    void font_open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void font_find_optimum(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);
    void font_get_info(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx);
    void font_get_char_info(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx);
    void font_get_glyph(psprecomp::Runtime &runtime,
                        psprecomp::AllegrexContext &ctx);
    void font_get_char_image_rect(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx);
    void font_open_user(psprecomp::Runtime &runtime,
                        psprecomp::AllegrexContext &ctx);
    void font_get_num_list(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);
    void font_get_font_list(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx);
    void font_get_info_by_index(psprecomp::Runtime &runtime,
                                psprecomp::AllegrexContext &ctx);
    void font_find_font(psprecomp::Runtime &runtime,
                        psprecomp::AllegrexContext &ctx);
    void font_calc_memory_size(psprecomp::Runtime &runtime,
                               psprecomp::AllegrexContext &ctx);
    void font_shadow_info(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);
    void font_shadow_glyph(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);
    void font_shadow_rect(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);
    void font_glyph_clip(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx);
    void font_close(psprecomp::Runtime &runtime,
                    psprecomp::AllegrexContext &ctx);
    void font_done(psprecomp::Runtime &runtime,
                   psprecomp::AllegrexContext &ctx);
    void font_set_alt(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx);

    // Font list/style descriptor fill (168 bytes, style name "Host Sans").
    void font_fill_style(psprecomp::Runtime &runtime,
                         std::uint32_t style_pointer);

    // Current rasterized glyph pixel height (default 16, clamp 6..48).
    int pixel_height_ = 16;
};

} // namespace tow1::features::font
