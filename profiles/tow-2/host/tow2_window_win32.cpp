// Win32 presenter backend for the ToW2 host.  Everything platform neutral
// lives in tow2_window.cpp; this file only owns the window, its message loop
// and the keyboard->pad mapping.
#include "tow2_presenter.hpp"
#include "tow2_env.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace tow2::presenter {
namespace {

constexpr std::uint32_t kWidth = 480u;
constexpr std::uint32_t kHeight = 272u;
constexpr std::uint32_t kPresentMessage = WM_APP + 1u;

std::atomic<bool> g_close_requested{false};
std::atomic<std::uint32_t> g_buttons{0u};

#if defined(_WIN32)
HWND g_hwnd = nullptr;
std::thread g_thread;
unsigned g_scale = 2u;
std::mutex g_mutex;
std::condition_variable g_ready;
std::vector<std::uint32_t> g_frame;

void paint(HWND hwnd) {
    PAINTSTRUCT paint_struct{};
    HDC dc = BeginPaint(hwnd, &paint_struct);
    RECT client{};
    GetClientRect(hwnd, &client);
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    std::vector<std::uint32_t> pixels;
    {
        std::lock_guard lock(g_mutex);
        if (!g_frame.empty()) pixels = g_frame;
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(kWidth);
    info.bmiHeader.biHeight = -static_cast<LONG>(kHeight);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    if (pixels.empty()) {
        HBRUSH brush = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(dc, &client, brush);
        DeleteObject(brush);
    } else {
        SetStretchBltMode(dc, COLORONCOLOR);
        StretchDIBits(dc, 0, 0, width, height, 0, 0,
                      static_cast<int>(kWidth), static_cast<int>(kHeight),
                      pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
    }
    EndPaint(hwnd, &paint_struct);
}

std::uint32_t key_to_button(WPARAM key) {
    switch (key) {
    case VK_UP: return 0x0010u;
    case VK_RIGHT: return 0x0020u;
    case VK_DOWN: return 0x0040u;
    case VK_LEFT: return 0x0080u;
    case VK_RETURN: return 0x0008u; // Start
    case VK_BACK: return 0x0001u;   // Select
    case 'Z': return 0x4000u;       // Cross
    case 'X': return 0x2000u;       // Circle
    case 'A': return 0x1000u;       // Triangle
    case 'S': return 0x8000u;       // Square
    case 'Q': return 0x0100u;       // L trigger
    case 'W': return 0x0200u;       // R trigger
    default: return 0u;
    }
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_PAINT:
        paint(hwnd);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_KEYDOWN:
        g_buttons.fetch_or(key_to_button(wparam));
        return 0;
    case WM_KEYUP:
        g_buttons.fetch_and(~key_to_button(wparam));
        return 0;
    case WM_SETFOCUS:
        g_buttons.store(0u);
        return 0;
    case WM_KILLFOCUS:
        g_buttons.store(0u);
        return 0;
    case kPresentMessage:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_CLOSE:
        g_close_requested.store(true);
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProc(hwnd, message, wparam, lparam);
    }
}

void window_thread() {
    const HINSTANCE instance = GetModuleHandle(nullptr);
    const wchar_t *class_name = L"Tow2NativeDisplay";
    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
    window_class.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    window_class.lpszClassName = class_name;
    RegisterClassExW(&window_class);

    RECT rect{0, 0, static_cast<LONG>(kWidth * g_scale),
              static_cast<LONG>(kHeight * g_scale)};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX, FALSE);
    g_hwnd = CreateWindowExW(0, class_name, L"Tales of the World: Radiant Mythology 2",
                             WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX,
                             CW_USEDEFAULT, CW_USEDEFAULT,
                             rect.right - rect.left, rect.bottom - rect.top,
                             nullptr, nullptr, instance, nullptr);
    {
        std::lock_guard lock(g_mutex);
        g_ready.notify_all();
    }
    if (g_hwnd == nullptr) return;
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    MSG message{};
    while (!g_close_requested.load() && GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}
#endif

} // namespace

bool start() {
    if (const char *scale = tow2::env_value("PSPRECOMP_TOW2_SCALE"); scale != nullptr) {
        const int value = std::atoi(scale);
        if (value >= 1 && value <= 8) {
#if defined(_WIN32)
            g_scale = static_cast<unsigned>(value);
#endif
        }
    }
#if defined(_WIN32)
    g_thread = std::thread(window_thread);
    std::unique_lock lock(g_mutex);
    g_ready.wait_for(lock, std::chrono::seconds(3),
                     [] { return g_hwnd != nullptr || g_close_requested.load(); });
    return true;
#else
    return false;
#endif
}

void pump() {}

void submit(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height) {
#if defined(_WIN32)
    if (rgba == nullptr || width != kWidth || height != kHeight) return;
    {
        std::lock_guard lock(g_mutex);
        g_frame.assign(rgba, rgba + static_cast<std::size_t>(width) * height);
    }
    if (g_hwnd != nullptr) PostMessageW(g_hwnd, kPresentMessage, 0, 0);
#else
    (void)rgba;
    (void)width;
    (void)height;
#endif
}

std::uint32_t buttons() {
    return g_buttons.load();
}

void shutdown() {
    g_close_requested.store(true);
#if defined(_WIN32)
    if (g_hwnd != nullptr) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    if (g_thread.joinable()) g_thread.join();
#endif
}

} // namespace tow2::presenter
