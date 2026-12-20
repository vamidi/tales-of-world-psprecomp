// setenv() is POSIX; the toolchain compiles with -std=c++20 (strict ANSI), so
// request the POSIX 2008 surface before any system header is included.
#define _POSIX_C_SOURCE 200809L

// Nintendo Switch process layer for the ToW1 host: SD paths, log redirection
// and applet lifecycle.  The guest runtime itself is platform neutral.
#include "nx_platform.hpp"

#if defined(__SWITCH__)

#include <switch.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

extern "C" {
// Run as a regular application so the Homebrew Menu can give us the larger
// memory profile (title takeover) when the game needs it.
u32 __nx_applet_type = AppletType_Default;
}

namespace tow1::nx {
namespace {

bool g_initialized = false;
constexpr const char *kRoot = "sdmc:/switch/tow1";

void make_directory(const char *path) {
    mkdir(path, 0777);
}

// The desktop diagnostics are all environment variables.  A homebrew launch has
// no environment, so read KEY=VALUE lines from tow1.cfg and publish them with
// setenv -- the rest of the host reads them through tow1_env.hpp (getenv_s on
// MSVC, plain getenv fallback on newlib).
void load_config(const char *path) {
    std::FILE *file = std::fopen(path, "r");
    if (file == nullptr) return;
    char line[512];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        char *cursor = line;
        while (*cursor == ' ' || *cursor == '\t') ++cursor;
        if (*cursor == '\0' || *cursor == '\n' || *cursor == '\r' || *cursor == '#')
            continue;
        char *equals = std::strchr(cursor, '=');
        if (equals == nullptr) continue;
        *equals = '\0';
        char *key_end = equals;
        while (key_end > cursor && (key_end[-1] == ' ' || key_end[-1] == '\t')) --key_end;
        *key_end = '\0';
        char *value = equals + 1;
        while (*value == ' ' || *value == '\t') ++value;
        char *value_end = value + std::strlen(value);
        while (value_end > value && (value_end[-1] == '\n' || value_end[-1] == '\r' ||
                                     value_end[-1] == ' ' || value_end[-1] == '\t')) {
            *--value_end = '\0';
        }
        if (*cursor != '\0') setenv(cursor, value, 1);
    }
    std::fclose(file);
}

} // namespace

void init() {
    if (g_initialized) return;
    g_initialized = true;

    make_directory("sdmc:/switch");
    make_directory(kRoot);
    make_directory("sdmc:/switch/tow1/logs");
    make_directory("sdmc:/switch/tow1/game");

    // The profile logs through std::cout/std::cerr; on Switch there is no
    // console, so both go to one SD file.
    if (std::FILE *log = std::freopen("sdmc:/switch/tow1/logs/tow1.log", "w", stdout))
        std::setvbuf(log, nullptr, _IOLBF, 0);
    if (std::FILE *err = std::freopen("sdmc:/switch/tow1/logs/tow1.err.log", "w", stderr))
        std::setvbuf(err, nullptr, _IOLBF, 0);

    load_config("sdmc:/switch/tow1/tow1.cfg");

    // HOME must not kill the process while the guest still has files open.
    appletLockExit();
    appletSetFocusHandlingMode(AppletFocusHandlingMode_NoSuspend);

    // Do NOT widen the main thread's affinity.  Widening it let the guest's
    // own threads run truly concurrently (sound/display/file threads), which
    // raced the presenter and produced alternating black frames.  The GE
    // workers are host-only and pin themselves to cores 1/2 separately, so the
    // raster speedup is kept without running guest code in parallel.
    s32 preferred = -1;
    u64 affinity = 0;
    if (R_SUCCEEDED(svcGetThreadCoreMask(&preferred, &affinity, threadGetCurHandle())))
        std::fprintf(stderr, "[tow1-nx] main thread affinity mask=0x%llX (left as-is)\n",
                     static_cast<unsigned long long>(affinity));
}

const char *root_dir() {
    return kRoot;
}

bool applet_alive() {
    return appletMainLoop();
}

void exit_now(int code) {
    std::fflush(nullptr);
    std::exit(code);
}

} // namespace tow1::nx

#endif
