// setenv() is POSIX; the toolchain compiles with -std=c++20 (strict ANSI), so
// request the POSIX 2008 surface before any system header is included.
#define _POSIX_C_SOURCE 200809L

// Nintendo Switch process layer for the ToW3 host: SD paths, log redirection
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

namespace tow3::nx {
namespace {

bool g_initialized = false;
constexpr const char *kRoot = "sdmc:/switch/tow3";

void make_directory(const char *path) {
    mkdir(path, 0777);
}

// The desktop diagnostics are all environment variables.  A homebrew launch has
// no environment, so read KEY=VALUE lines from tow3.cfg and publish them with
// setenv.  The rest of the host reads them through tow3_env.hpp (getenv_s on
// MSVC, plain getenv on newlib where Annex K's getenv_s is unavailable).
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
    make_directory("sdmc:/switch/tow3/logs");
    make_directory("sdmc:/switch/tow3/game");

    // The profile logs through std::cout/std::cerr; on Switch there is no
    // console, so both go to one SD file.  newlib's devoptab files do not
    // reliably honour line buffering, and a hard kill would lose the tail of a
    // crashed run, so keep them unbuffered: every diagnostic reaches the SD.
    if (std::FILE *log = std::freopen("sdmc:/switch/tow3/logs/tow3.log", "w", stdout))
        std::setvbuf(log, nullptr, _IONBF, 0);
    if (std::FILE *err = std::freopen("sdmc:/switch/tow3/logs/tow3.err.log", "w", stderr))
        std::setvbuf(err, nullptr, _IONBF, 0);

    load_config("sdmc:/switch/tow3/tow3.cfg");

    // HOME must not kill the process while the guest still has files open.
    appletLockExit();
    appletSetFocusHandlingMode(AppletFocusHandlingMode_NoSuspend);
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

} // namespace tow3::nx

#endif
