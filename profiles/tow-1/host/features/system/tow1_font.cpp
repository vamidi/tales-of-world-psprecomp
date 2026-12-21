// sceLibFont HLE feature for ToW1.
//
// See tow1_font.hpp for the guest font structures, layout and env knobs.
#include "tow1_font.hpp"

#include "tow1_env.hpp"
#include "tow1_hostfont.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

namespace tow1::features::font {
namespace {

constexpr std::uint32_t kFontLibHandle = 0x08801000u;
constexpr std::uint32_t kFontHandle = 0x08801100u;

} // namespace

bool LibFontFeature::diag_enabled() {
    static const bool enabled = tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG");
    return enabled;
}

static float load_float(psprecomp::GuestMemory &memory, std::uint32_t address) {
    const std::uint32_t bits = memory.load32(address);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static void store_float(psprecomp::GuestMemory &memory, std::uint32_t address, float value) {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(bits));
    memory.store32(address, bits);
}

void LibFontFeature::font_new_lib(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG")) {
        std::cerr << "[tow1-font] new-lib data=" << psprecomp::hex32(ctx.gpr[4])
                  << " error=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
    }
    const std::uint32_t error_pointer = ctx.gpr[5];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, kFontLibHandle);
}

void LibFontFeature::font_open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG")) {
        std::cerr << "[tow1-font] open lib=" << psprecomp::hex32(ctx.gpr[4])
                  << " index=" << ctx.gpr[5]
                  << " mode=" << psprecomp::hex32(ctx.gpr[6]) << "\n";
    }
    const std::uint32_t error_pointer = ctx.gpr[7];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, kFontHandle);
}

void LibFontFeature::font_find_optimum(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t style_pointer = ctx.gpr[5];
    if (style_pointer != 0u && runtime.memory().contains(style_pointer, 8u)) {
        const float style_height = load_float(runtime.memory(), style_pointer + 4u);
        if (style_height > 0.0f) {
            pixel_height_ = std::clamp(
                static_cast<int>(std::lround(style_height)), 6, 48);
        }
        if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG")) {
            std::cerr << "[tow1-font] optimum width="
                      << load_float(runtime.memory(), style_pointer)
                      << " height=" << style_height
                      << " pixel=" << pixel_height_ << "\n";
        }
    }
    const std::uint32_t error_pointer = ctx.gpr[6];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, 0u); // font index 0
}

void LibFontFeature::font_get_info(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG")) {
        std::cerr << "[tow1-font] get-info handle=" << psprecomp::hex32(ctx.gpr[4])
                  << " info=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
    }
    const std::uint32_t info_pointer = ctx.gpr[5];
    if (info_pointer == 0u || !runtime.memory().contains(info_pointer, 264u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    const int pixel = std::clamp(pixel_height_, 6, 48);
    runtime.memory().zero(info_pointer, 264u);
    // SceFontInfo: maxFixed at +0, maxFloat at +40, maxWidth +80,
    // maxHeight +82, characters +84, subCharacters +88, fontStyle +92,
    // depth +260, unknown +261.
    runtime.memory().store32(info_pointer + 0u, static_cast<std::uint32_t>(pixel));
    runtime.memory().store32(info_pointer + 4u, static_cast<std::uint32_t>(pixel));
    runtime.memory().store32(info_pointer + 8u, static_cast<std::uint32_t>(pixel));
    runtime.memory().store32(info_pointer + 12u, 0u);
    runtime.memory().store32(info_pointer + 16u,
                             static_cast<std::uint32_t>(pixel) << 24u);
    runtime.memory().store32(info_pointer + 20u, 0u);
    runtime.memory().store32(info_pointer + 24u, 0u);
    runtime.memory().store32(info_pointer + 28u,
                             static_cast<std::uint32_t>(pixel) << 24u);
    store_float(runtime.memory(), info_pointer + 40u, static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 44u, static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 48u, static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 52u, 0.0f);
    store_float(runtime.memory(), info_pointer + 56u,
                static_cast<float>(pixel) * 0.5f);
    store_float(runtime.memory(), info_pointer + 60u, 0.0f);
    store_float(runtime.memory(), info_pointer + 64u, 0.0f);
    store_float(runtime.memory(), info_pointer + 68u, static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 72u, 0.0f);
    store_float(runtime.memory(), info_pointer + 76u, 0.0f);
    runtime.memory().store16(info_pointer + 80u, static_cast<std::uint16_t>(pixel));
    runtime.memory().store16(info_pointer + 82u, static_cast<std::uint16_t>(pixel));
    runtime.memory().store32(info_pointer + 84u, 0x10000u);
    runtime.memory().store32(info_pointer + 88u, 0u);
    store_float(runtime.memory(), info_pointer + 92u, static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 96u, static_cast<float>(pixel));
    runtime.memory().store16(info_pointer + 112u, 0u); // family
    runtime.memory().store16(info_pointer + 114u, 1u); // style regular
    runtime.memory().store16(info_pointer + 118u, 2u); // English
    runtime.memory().store8(info_pointer + 260u, 8u);
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::font_get_char_info(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG")) {
        static std::uint32_t logged = 0u;
        if (logged < 24u) {
            ++logged;
            std::cerr << "[tow1-font] char-info handle=" << psprecomp::hex32(ctx.gpr[4])
                      << " char=" << psprecomp::hex32(ctx.gpr[5])
                      << " info=" << psprecomp::hex32(ctx.gpr[6]) << "\n";
        }
    }
    const std::uint32_t info_pointer = ctx.gpr[6];
    if (info_pointer == 0u || !runtime.memory().contains(info_pointer, 60u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    HostGlyph glyph;
    rasterize_host_glyph(ctx.gpr[5] & 0xFFFFu, pixel_height_, glyph);
    runtime.memory().zero(info_pointer, 60u);
    const std::uint32_t width = static_cast<std::uint32_t>(
        glyph.width > 0 ? glyph.width : glyph.advance);
    const std::uint32_t height = static_cast<std::uint32_t>(glyph.height);
    runtime.memory().store32(info_pointer + 0u, width);
    runtime.memory().store32(info_pointer + 4u, height);
    runtime.memory().store32(info_pointer + 8u, static_cast<std::uint32_t>(glyph.left));
    runtime.memory().store32(info_pointer + 12u, static_cast<std::uint32_t>(glyph.top));
    // SceFontCharacterData at +16.  Metrics are 26.6 fixed point.
    runtime.memory().store32(info_pointer + 16u,
                             static_cast<std::uint32_t>(glyph.advance) << 6u);
    runtime.memory().store32(info_pointer + 20u,
                             static_cast<std::uint32_t>(pixel_height_) << 6u);
    runtime.memory().store32(info_pointer + 24u,
                             static_cast<std::uint32_t>(glyph.top) << 6u);
    runtime.memory().store32(info_pointer + 28u,
                             static_cast<std::uint32_t>(glyph.top - glyph.height) << 6u);
    runtime.memory().store32(info_pointer + 32u,
                             static_cast<std::uint32_t>(glyph.left) << 6u);
    runtime.memory().store32(info_pointer + 36u,
                             static_cast<std::uint32_t>(glyph.top) << 6u);
    runtime.memory().store32(info_pointer + 40u,
                             static_cast<std::uint32_t>(glyph.left) << 6u);
    runtime.memory().store32(info_pointer + 44u,
                             static_cast<std::uint32_t>(glyph.top) << 6u);
    runtime.memory().store32(info_pointer + 48u,
                             static_cast<std::uint32_t>(glyph.advance) << 6u);
    runtime.memory().store32(info_pointer + 52u, 0u);
    ctx.set_gpr(2, 0u);
}

static void font_draw_glyph_to_image(psprecomp::GuestMemory &memory,
                              std::uint32_t image_pointer,
                              const HostGlyph &glyph) {
    if (glyph.width <= 0 || glyph.height <= 0) return;
    const std::uint32_t format = memory.load32(image_pointer + 0u);
    if (format != 0u && format != 2u) return;
    const std::int32_t x_fixed = static_cast<std::int32_t>(
        memory.load32(image_pointer + 4u));
    const std::int32_t y_fixed = static_cast<std::int32_t>(
        memory.load32(image_pointer + 8u));
    const int origin_x = x_fixed >> 6;
    const int origin_y = y_fixed >> 6;
    const int x_fraction = x_fixed & 0x3F;
    const std::uint32_t buffer_width = memory.load16(image_pointer + 12u);
    const std::uint32_t buffer_height = memory.load16(image_pointer + 14u);
    const std::uint32_t bytes_per_line = memory.load16(image_pointer + 16u);
    const std::uint32_t base = memory.load32(image_pointer + 20u);
    if (base == 0u || bytes_per_line == 0u) return;

    auto sample = [&](int x, int y) -> int {
        if (x < 0 || y < 0 || x >= glyph.width || y >= glyph.height) return 0;
        const std::uint8_t value =
            glyph.pixels[static_cast<std::size_t>(y * glyph.width + x)];
        return format == 0u ? (value >> 4) : value;
    };

    for (int y = 0; y < glyph.height; ++y) {
        for (int x = 0; x < glyph.width; ++x) {
            const int a = sample(x - 1, y);
            const int b = sample(x, y);
            const int blended = (a * x_fraction) / 64 +
                                (b * (64 - x_fraction) + 63) / 64;
            if (blended == 0) continue;
            const int dest_x = origin_x + x;
            const int dest_y = origin_y + y;
            if (dest_x < 0 || dest_y < 0 ||
                dest_x >= static_cast<int>(buffer_width) ||
                dest_y >= static_cast<int>(buffer_height)) {
                continue;
            }
            if (format == 0u) {
                const std::uint32_t address =
                    base + static_cast<std::uint32_t>(dest_y) * bytes_per_line +
                    static_cast<std::uint32_t>(dest_x / 2);
                const int shift = ((dest_x & 1) != 0) ? 4 : 0;
                const std::uint8_t old_value = memory.load8(address);
                const int old_pixel = (old_value >> shift) & 0x0F;
                const int new_pixel = std::min(old_pixel + blended, 15);
                const std::uint8_t new_value = static_cast<std::uint8_t>(
                    (old_value & ~(0x0F << shift)) | (new_pixel << shift));
                memory.store8(address, new_value);
            } else {
                const std::uint32_t address =
                    base + static_cast<std::uint32_t>(dest_y) * bytes_per_line +
                    static_cast<std::uint32_t>(dest_x);
                const int old_pixel = memory.load8(address);
                const int new_pixel = std::min(old_pixel + blended, 255);
                memory.store8(address, static_cast<std::uint8_t>(new_pixel));
            }
        }
    }
}

void LibFontFeature::font_get_glyph(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG")) {
        static std::uint32_t logged = 0u;
        if (logged < 24u) {
            ++logged;
            std::cerr << "[tow1-font] glyph handle=" << psprecomp::hex32(ctx.gpr[4])
                      << " char=" << psprecomp::hex32(ctx.gpr[5])
                      << " image=" << psprecomp::hex32(ctx.gpr[6])
                      << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
        }
    }
    const std::uint32_t image_pointer = ctx.gpr[6];
    if (image_pointer == 0u || !runtime.memory().contains(image_pointer, 24u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    const std::int32_t image_x = static_cast<std::int32_t>(
        runtime.memory().load32(image_pointer + 4u));
    const std::int32_t image_y = static_cast<std::int32_t>(
        runtime.memory().load32(image_pointer + 8u));
    if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG")) {
        static std::uint32_t logged_images = 0u;
        if (logged_images < 4u) {
            ++logged_images;
            std::cerr << "[tow1-font] image-before fmt="
                      << runtime.memory().load32(image_pointer)
                      << " x=" << image_x << " y=" << image_y
                      << " w=" << runtime.memory().load16(image_pointer + 12u)
                      << " h=" << runtime.memory().load16(image_pointer + 14u)
                      << " bpl=" << runtime.memory().load16(image_pointer + 16u)
                      << " data=" << psprecomp::hex32(
                             runtime.memory().load32(image_pointer + 20u)) << "\n";
        }
    }
    HostGlyph glyph;
    rasterize_host_glyph(ctx.gpr[5] & 0xFFFFu, pixel_height_, glyph);
    if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG")) {
        static std::uint32_t dumped = 0u;
        if (dumped < 8u) {
            ++dumped;
            std::size_t ink = 0u;
            for (const std::uint8_t pixel : glyph.pixels) ink += pixel != 0u ? 1u : 0u;
            std::cerr << "[tow1-font] glyph-pixels char=" << psprecomp::hex32(ctx.gpr[5])
                      << " size=" << glyph.width << 'x' << glyph.height
                      << " ink=" << ink << " advance=" << glyph.advance << "\n";
            if (const char *path = tow1::env_value("PSPRECOMP_TOW1_FONT_GLYPH_DUMP");
                path != nullptr && *path != '\0' &&
                glyph.width > 0 && glyph.height > 0) {
                std::ofstream out(path, std::ios::binary);
                if (out) {
                    out << "P5\n" << glyph.width << ' ' << glyph.height << "\n255\n";
                    out.write(reinterpret_cast<const char *>(glyph.pixels.data()),
                              static_cast<std::streamsize>(glyph.pixels.size()));
                }
            }
        }
    }
    font_draw_glyph_to_image(runtime.memory(), image_pointer, glyph);
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::font_get_char_image_rect(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx) {
    const std::uint32_t rect_pointer = ctx.gpr[6];
    if (rect_pointer == 0u || !runtime.memory().contains(rect_pointer, 4u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    HostGlyph glyph;
    rasterize_host_glyph(ctx.gpr[5] & 0xFFFFu, pixel_height_, glyph);
    runtime.memory().store16(rect_pointer + 0u,
                             static_cast<std::uint16_t>(std::clamp(glyph.width, 0, 64)));
    runtime.memory().store16(rect_pointer + 2u,
                             static_cast<std::uint16_t>(std::clamp(glyph.height, 0, 64)));
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::font_open_user(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (tow1::env_present("PSPRECOMP_TOW1_LIBFONT_DIAG") && ctx.gpr[5] != 0u &&
        runtime.memory().contains(ctx.gpr[5], 1u)) {
        std::cerr << "[tow1-font] open-user path=\""
                  << runtime.memory().read_c_string(ctx.gpr[5], 256u) << "\"\n";
    }
    if (ctx.gpr[7] != 0u && runtime.memory().contains(ctx.gpr[7], 4u)) {
        runtime.memory().store32(ctx.gpr[7], 0u);
    }
    ctx.set_gpr(2, kFontHandle);
}

void LibFontFeature::font_get_num_list(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (ctx.gpr[5] != 0u && runtime.memory().contains(ctx.gpr[5], 4u)) {
        runtime.memory().store32(ctx.gpr[5], 0u);
    }
    ctx.set_gpr(2, 1u);
}

void LibFontFeature::font_fill_style(psprecomp::Runtime &runtime, std::uint32_t style_pointer) {
    if (style_pointer == 0u || !runtime.memory().contains(style_pointer, 168u)) return;
    runtime.memory().zero(style_pointer, 168u);
    store_float(runtime.memory(), style_pointer + 0u,
                static_cast<float>(pixel_height_));
    store_float(runtime.memory(), style_pointer + 4u,
                static_cast<float>(pixel_height_));
    store_float(runtime.memory(), style_pointer + 16u, 1.0f);
    runtime.memory().store16(style_pointer + 20u, 0u);
    runtime.memory().store16(style_pointer + 22u, 1u);
    runtime.memory().store16(style_pointer + 26u, 2u);
    const char name[] = "Host Sans";
    for (std::size_t index = 0; index + 1u < sizeof(name); ++index) {
        runtime.memory().store8(style_pointer + 32u + static_cast<std::uint32_t>(index),
                                static_cast<std::uint8_t>(name[index]));
    }
}

void LibFontFeature::font_get_font_list(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t output = ctx.gpr[5];
    const std::uint32_t count = ctx.gpr[6];
    if (output != 0u && count != 0u) font_fill_style(runtime, output);
    ctx.set_gpr(2, count != 0u ? 1u : 0u);
}

void LibFontFeature::font_get_info_by_index(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx) {
    font_fill_style(runtime, ctx.gpr[5]);
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::font_find_font(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    font_find_optimum(runtime, ctx);
}

void LibFontFeature::font_calc_memory_size(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx) {
    if (ctx.gpr[6] != 0u && runtime.memory().contains(ctx.gpr[6], 4u)) {
        runtime.memory().store32(ctx.gpr[6], 0u);
    }
    ctx.set_gpr(2, 0x4000u);
}

void LibFontFeature::font_shadow_info(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    font_get_char_info(runtime, ctx);
}

void LibFontFeature::font_shadow_glyph(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    font_get_glyph(runtime, ctx);
}

void LibFontFeature::font_shadow_rect(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    font_get_char_image_rect(runtime, ctx);
}

void LibFontFeature::font_glyph_clip(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    font_get_glyph(runtime, ctx);
}

void LibFontFeature::font_close(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::font_done(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::font_set_alt(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}


void LibFontFeature::register_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceLibFont", 0x67F17ED7u, // sceFontNewLib
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_new_lib(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xA834319Du, // sceFontOpen
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_open(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x099EF33Cu, // sceFontFindOptimumFont
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_find_optimum(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x0DA7535Eu, // sceFontGetFontInfo
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_get_info(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xDCC80C2Fu, // sceFontGetCharInfo
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_get_char_info(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x980F4895u, // sceFontGetCharGlyphImage
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_get_glyph(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x5C3E4A9Eu, // sceFontGetCharImageRect
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_get_char_image_rect(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x57FCB733u, // sceFontOpenUserFile
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_open_user(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xBB8E7FE6u, // sceFontOpenUserMemory
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_open_user(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x27F6E642u, // sceFontGetNumFontList
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_get_num_list(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xBC75D85Bu, // sceFontGetFontList
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_get_font_list(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x5333322Du, // sceFontGetFontInfoByIndexNumber
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_get_info_by_index(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x681E61A7u, // sceFontFindFont
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_find_font(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x2F67356Au, // sceFontCalcMemorySize
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_calc_memory_size(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xAA3DE7B5u, // sceFontGetShadowInfo
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_shadow_info(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x48B06520u, // sceFontGetShadowImageRect
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_shadow_rect(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x568BE516u, // sceFontGetShadowGlyphImage
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_shadow_glyph(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xCA1E6945u, // sceFontGetCharGlyphImage_Clip
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_glyph_clip(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x5DCF6858u, // sceFontGetShadowGlyphImage_Clip
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_glyph_clip(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x48293280u, // sceFontSetResolution
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0x74B21701u, // sceFontPixelToPointH
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.fpr[0] = ctx.fpr[12];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0xF8F0752Eu, // sceFontPixelToPointV
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.fpr[0] = ctx.fpr[12];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0x472694CDu, // sceFontPointToPixelH
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.fpr[0] = ctx.fpr[12];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0x3C4B7E82u, // sceFontPointToPixelV
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.fpr[0] = ctx.fpr[12];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0x3AEA8CB6u, // sceFontClose
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_close(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x574B6FBCu, // sceFontDoneLib
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_done(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xEE232411u, // sceFontSetAltCharacterCode
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_set_alt(rt, ctx);
        });
}

} // namespace tow1::features::font
