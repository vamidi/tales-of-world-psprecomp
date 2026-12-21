#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow2_scheduler.hpp"

#include <cstdint>

// sceLibFont guest HLE for Tales of the World: Radiant Mythology 2.
//
// The guest uses a single logical font library and font handle; glyphs are
// rasterized on the host through tow2_hostfont.hpp (GDI on Windows, FreeType
// on Switch) and copied into the guest's 4-bit or 8-bit glyph image buffer.
// The class owns the selected pixel height and the diagnostic log counter so
// the HLE registrations never depend on file-scope mutable state.
//
// Guest structures written
// ------------------------
//   font info (264 bytes)      SceFontInfo metrics derived from pixel height
//   char info (60 bytes)       width/height/left/top/advance and 26.6 metrics
//   char image rect (4 bytes)  u16 width/height clamped to 64
//   glyph image (24-byte desc) format (+0), x/y 26.6 (+4/+8), buffer
//                              width/height (+12/+14), stride (+16), base (+20)
//
// Environment knob
// ----------------
//   PSPRECOMP_TOW2_LIBFONT_DIAG=1  log glyph rasterization after 25 s
namespace tow2 {

struct HostGlyph;

class LibFontFeature {
public:
    explicit LibFontFeature(Scheduler &scheduler);
    LibFontFeature(const LibFontFeature &) = delete;
    LibFontFeature &operator=(const LibFontFeature &) = delete;

    // Installs the sceLibFont NID handlers. Must be called once from
    // register_hle before the runtime starts.
    void register_hle(psprecomp::Runtime &runtime);

private:
    static constexpr std::uint32_t kFontLibHandle = 0x08801000u;
    static constexpr std::uint32_t kFontHandle = 0x08801100u;

    static float load_float(psprecomp::GuestMemory &memory, std::uint32_t address);
    static void store_float(psprecomp::GuestMemory &memory, std::uint32_t address,
                            float value);

    void new_lib(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void find_optimum(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void get_font_info(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void get_char_info(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void get_glyph(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void get_char_image_rect(psprecomp::Runtime &runtime,
                             psprecomp::AllegrexContext &ctx);
    void log_glyph(psprecomp::Runtime &runtime,
                   const psprecomp::AllegrexContext &ctx,
                   const HostGlyph &glyph,
                   std::uint32_t image_pointer);
    static void draw_glyph_to_image(psprecomp::GuestMemory &memory,
                                    std::uint32_t image_pointer,
                                    const HostGlyph &glyph);

    Scheduler &scheduler_;
    int pixel_height_ = 16;
    std::uint32_t diag_logged_ = 0u;
};

} // namespace tow2
