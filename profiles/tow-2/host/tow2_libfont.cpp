// sceLibFont guest HLE for ToW2. See tow2_libfont.hpp for the guest structures
// and environment switches.
#include "tow2_libfont.hpp"

#include "tow2_env.hpp"
#include "tow2_hostfont.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>

namespace tow2 {

LibFontFeature::LibFontFeature(Scheduler &scheduler) : scheduler_(scheduler) {}

float LibFontFeature::load_float(psprecomp::GuestMemory &memory,
                                 std::uint32_t address) {
    const std::uint32_t bits = memory.load32(address);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void LibFontFeature::store_float(psprecomp::GuestMemory &memory,
                                 std::uint32_t address, float value) {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(bits));
    memory.store32(address, bits);
}

void LibFontFeature::new_lib(psprecomp::Runtime &runtime,
                             psprecomp::AllegrexContext &ctx) {
    const std::uint32_t error_pointer = ctx.gpr[5];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, kFontLibHandle);
}

void LibFontFeature::open(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx) {
    const std::uint32_t error_pointer = ctx.gpr[7];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, kFontHandle);
}

void LibFontFeature::find_optimum(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx) {
    const std::uint32_t style_pointer = ctx.gpr[5];
    if (style_pointer != 0u && runtime.memory().contains(style_pointer, 8u)) {
        const float style_height =
            load_float(runtime.memory(), style_pointer + 4u);
        if (style_height > 0.0f) {
            pixel_height_ = std::clamp(
                static_cast<int>(std::lround(style_height)), 6, 48);
        }
    }
    const std::uint32_t error_pointer = ctx.gpr[6];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, 0u); // font index 0
}

void LibFontFeature::get_font_info(psprecomp::Runtime &runtime,
                                   psprecomp::AllegrexContext &ctx) {
    const std::uint32_t info_pointer = ctx.gpr[5];
    if (info_pointer == 0u || !runtime.memory().contains(info_pointer, 264u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    const int pixel = std::clamp(pixel_height_, 6, 48);
    runtime.memory().zero(info_pointer, 264u);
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
    store_float(runtime.memory(), info_pointer + 40u,
                static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 44u,
                static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 48u,
                static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 52u, 0.0f);
    store_float(runtime.memory(), info_pointer + 56u,
                static_cast<float>(pixel) * 0.5f);
    store_float(runtime.memory(), info_pointer + 60u, 0.0f);
    store_float(runtime.memory(), info_pointer + 64u, 0.0f);
    store_float(runtime.memory(), info_pointer + 68u,
                static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 72u, 0.0f);
    store_float(runtime.memory(), info_pointer + 76u, 0.0f);
    runtime.memory().store16(info_pointer + 80u,
                             static_cast<std::uint16_t>(pixel));
    runtime.memory().store16(info_pointer + 82u,
                             static_cast<std::uint16_t>(pixel));
    runtime.memory().store32(info_pointer + 84u, 0x10000u);
    runtime.memory().store32(info_pointer + 88u, 0u);
    store_float(runtime.memory(), info_pointer + 92u,
                static_cast<float>(pixel));
    store_float(runtime.memory(), info_pointer + 96u,
                static_cast<float>(pixel));
    runtime.memory().store16(info_pointer + 112u, 0u);
    runtime.memory().store16(info_pointer + 114u, 1u);
    runtime.memory().store16(info_pointer + 118u, 2u);
    runtime.memory().store8(info_pointer + 260u, 8u);
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::get_char_info(psprecomp::Runtime &runtime,
                                   psprecomp::AllegrexContext &ctx) {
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
    runtime.memory().store32(info_pointer + 8u,
                             static_cast<std::uint32_t>(glyph.left));
    runtime.memory().store32(info_pointer + 12u,
                             static_cast<std::uint32_t>(glyph.top));
    runtime.memory().store32(info_pointer + 16u,
                             static_cast<std::uint32_t>(glyph.advance) << 6u);
    runtime.memory().store32(info_pointer + 20u,
                             static_cast<std::uint32_t>(pixel_height_) << 6u);
    runtime.memory().store32(info_pointer + 24u,
                             static_cast<std::uint32_t>(glyph.top) << 6u);
    runtime.memory().store32(
        info_pointer + 28u,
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

void LibFontFeature::draw_glyph_to_image(psprecomp::GuestMemory &memory,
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
                dest_y >= static_cast<int>(buffer_height))
                continue;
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

void LibFontFeature::log_glyph(psprecomp::Runtime &runtime,
                               const psprecomp::AllegrexContext &ctx,
                               const HostGlyph &glyph,
                               std::uint32_t image_pointer) {
    if (!tow2::env_present("PSPRECOMP_TOW2_LIBFONT_DIAG") ||
        scheduler_.now_us() <= 25000000u || diag_logged_ >= 64u) {
        return;
    }
    ++diag_logged_;
    std::size_t ink = 0u;
    for (const std::uint8_t pixel : glyph.pixels)
        ink += pixel != 0u ? 1u : 0u;
    std::cerr << "[tow2-font] glyph char="
              << psprecomp::hex32(ctx.gpr[5])
              << " ra=" << psprecomp::hex32(ctx.gpr[31])
              << " obj=" << psprecomp::hex32(ctx.gpr[18])
              << " str=" << psprecomp::hex32(ctx.gpr[19])
              << " size=" << glyph.width << 'x' << glyph.height
              << " ink=" << ink
              << " fmt=" << runtime.memory().load32(image_pointer)
              << " w=" << runtime.memory().load16(image_pointer + 12u)
              << " h=" << runtime.memory().load16(image_pointer + 14u)
              << " bpl=" << runtime.memory().load16(image_pointer + 16u)
              << " data=" << psprecomp::hex32(
                     runtime.memory().load32(image_pointer + 20u))
              << "\n";
}

void LibFontFeature::get_glyph(psprecomp::Runtime &runtime,
                               psprecomp::AllegrexContext &ctx) {
    const std::uint32_t image_pointer = ctx.gpr[6];
    if (image_pointer == 0u || !runtime.memory().contains(image_pointer, 24u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    HostGlyph glyph;
    rasterize_host_glyph(ctx.gpr[5] & 0xFFFFu, pixel_height_, glyph);
    log_glyph(runtime, ctx, glyph, image_pointer);
    draw_glyph_to_image(runtime.memory(), image_pointer, glyph);
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::get_char_image_rect(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx) {
    const std::uint32_t rect = ctx.gpr[6];
    if (rect == 0u || !runtime.memory().contains(rect, 4u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    HostGlyph glyph;
    rasterize_host_glyph(ctx.gpr[5] & 0xFFFFu, pixel_height_, glyph);
    runtime.memory().store16(rect + 0u,
                             static_cast<std::uint16_t>(
                                 std::clamp(glyph.width, 0, 64)));
    runtime.memory().store16(rect + 2u,
                             static_cast<std::uint16_t>(
                                 std::clamp(glyph.height, 0, 64)));
    ctx.set_gpr(2, 0u);
}

void LibFontFeature::register_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceLibFont", 0x67F17ED7u, // sceFontNewLib
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            new_lib(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xA834319Du, // sceFontOpen
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            open(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x099EF33Cu, // sceFontFindOptimumFont
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            find_optimum(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x0DA7535Eu, // sceFontGetFontInfo
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_font_info(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0xDCC80C2Fu, // sceFontGetCharInfo
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_char_info(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x980F4895u, // sceFontGetCharGlyphImage
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_glyph(rt, ctx);
        });
    runtime.register_hle("sceLibFont", 0x3AEA8CB6u, // sceFontClose
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0x574B6FBCu, // sceFontDoneLib
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0xEE232411u, // sceFontSetAltCharacterCode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0x02D7F94Bu, // sceFontFlush
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceLibFont", 0x5C3E4A9Eu, // sceFontGetCharImageRect
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_char_image_rect(rt, ctx);
        });
}

} // namespace tow2
