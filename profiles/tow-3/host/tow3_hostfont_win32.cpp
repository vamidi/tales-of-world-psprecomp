// Win32 GDI implementation of the host glyph rasterizer (sceLibFont HLE).
#include "tow3_hostfont.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cstdint>
#include <vector>

namespace tow3 {
namespace {

#if defined(_WIN32)
struct HostFontState {
    HDC dc = nullptr;
    HFONT font = nullptr;
    int height = 0;
};

HostFontState g_host_font;

void set_face_name(LOGFONTW &lf, const wchar_t *name) {
    std::fill(std::begin(lf.lfFaceName), std::end(lf.lfFaceName), L'\0');
    std::size_t index = 0u;
    while (name[index] != L'\0' &&
           index + 1u < std::size(lf.lfFaceName)) {
        lf.lfFaceName[index] = name[index];
        ++index;
    }
}

void ensure_host_font(int pixel_height) {
    if (g_host_font.dc == nullptr) g_host_font.dc = CreateCompatibleDC(nullptr);
    if (g_host_font.font != nullptr && g_host_font.height == pixel_height) return;
    if (g_host_font.font != nullptr) {
        // Deselect before deleting: deleting a font still selected into the DC
        // is undefined and crashes on some drivers.
        SelectObject(g_host_font.dc, GetStockObject(SYSTEM_FONT));
        DeleteObject(g_host_font.font);
        g_host_font.font = nullptr;
    }
    LOGFONTW lf{};
    lf.lfHeight = -pixel_height;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = ANTIALIASED_QUALITY;
    lf.lfPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
    set_face_name(lf, L"Segoe UI");
    g_host_font.font = CreateFontIndirectW(&lf);
    if (g_host_font.font == nullptr) {
        set_face_name(lf, L"Arial");
        g_host_font.font = CreateFontIndirectW(&lf);
    }
    g_host_font.height = pixel_height;
    SelectObject(g_host_font.dc, g_host_font.font);
}
#endif

} // namespace

bool rasterize_host_glyph(unsigned int code, int pixel_height, HostGlyph &glyph) {
#if defined(_WIN32)
    ensure_host_font(pixel_height);
    if (g_host_font.dc == nullptr || g_host_font.font == nullptr) return false;
    MAT2 mat{};
    mat.eM11.value = 1;
    mat.eM22.value = 1;
    GLYPHMETRICS metrics{};
    if (code > 0xFFFFu) code = '?';
    DWORD size = GetGlyphOutlineW(g_host_font.dc, static_cast<UINT>(code),
                                  GGO_BITMAP, &metrics, 0, nullptr, &mat);
    if (size == GDI_ERROR) {
        code = '?';
        size = GetGlyphOutlineW(g_host_font.dc, static_cast<UINT>(code),
                                GGO_BITMAP, &metrics, 0, nullptr, &mat);
        if (size == GDI_ERROR) return false;
    }
    std::vector<std::uint8_t> raw(size);
    if (size != 0u &&
        GetGlyphOutlineW(g_host_font.dc, static_cast<UINT>(code), GGO_BITMAP,
                         &metrics, size, raw.data(), &mat) == GDI_ERROR)
        return false;
    glyph.width = static_cast<int>(metrics.gmBlackBoxX);
    glyph.height = static_cast<int>(metrics.gmBlackBoxY);
    glyph.left = metrics.gmptGlyphOrigin.x;
    glyph.top = metrics.gmptGlyphOrigin.y;
    glyph.advance = metrics.gmCellIncX;
    if (glyph.advance <= 0) glyph.advance = pixel_height / 2;
    if (glyph.width <= 0 || glyph.height <= 0) {
        glyph.width = glyph.height = 0;
        return true;
    }
    const int stride = static_cast<int>(((glyph.width + 31) / 32) * 4);
    if (size == 0u ||
        raw.size() < static_cast<std::size_t>(stride) *
                         static_cast<std::size_t>(glyph.height)) {
        glyph.width = glyph.height = 0;
        return true;
    }
    glyph.pixels.assign(static_cast<std::size_t>(glyph.width * glyph.height), 0u);
    for (int y = 0; y < glyph.height; ++y) {
        for (int x = 0; x < glyph.width; ++x) {
            const std::uint8_t byte =
                raw[static_cast<std::size_t>(y * stride + x / 8)];
            const bool set = ((byte >> (7 - (x & 7))) & 1u) != 0u;
            glyph.pixels[static_cast<std::size_t>(y * glyph.width + x)] =
                set ? 0xFFu : 0x00u;
        }
    }
    return true;
#else
    (void)code;
    (void)pixel_height;
    glyph.width = glyph.height = 0;
    return false;
#endif
}

} // namespace tow3
