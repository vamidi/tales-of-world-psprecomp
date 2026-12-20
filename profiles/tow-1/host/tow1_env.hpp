#pragma once

// Safe environment access for the tow-1 host.
//
// The C runtime's getenv() returns a pointer into the process environment block;
// the caller cannot bound the read and MSVC marks it deprecated for that
// reason. getenv_s() copies the value into a caller-owned buffer instead.
//
// Every tow-1 host environment lookup (diagnostics, feature gates, path
// overrides and scripts) goes through this header so the safe CRT contract
// lives in one place. The helper exposes only the two operations the host
// actually needs:
//
//   env_present("NAME") -> true when the variable is defined, even if empty.
//                          Matches the old `getenv("NAME") != nullptr` tests.
//   env_value("NAME")   -> null-terminated value, or nullptr when undefined.
//
// Returned pointers stay valid for eight further lookups on the same thread
// (the storage is a small thread-local ring). Treat the result as a borrowed
// view: copy the text into std::string if it must outlive the surrounding
// calls or be read after several other environment lookups.
//
// On devkitPro/newlib (Nintendo Switch) Annex K's getenv_s does not exist, so
// that platform keeps the plain getenv fallback. The Windows/MSVC target always
// uses getenv_s.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <vector>

namespace tow1 {

// Copy the current value of the named environment variable into a thread-local
// buffer and return its C string, or nullptr when the variable is not set.
[[nodiscard]] inline const char *env_value(const char *name) noexcept {
#if defined(_MSC_VER)
    struct Slot {
        std::vector<char> buffer;
    };
    // Eight slots keep independent lookups in one expression from clobbering
    // each other (e.g. comparing one variable while formatting another).
    thread_local std::array<Slot, 8> slots{};
    thread_local std::size_t next_slot = 0u;
    Slot &slot = slots[next_slot++ % slots.size()];
    if (slot.buffer.size() < 256u) slot.buffer.resize(256u);

    std::size_t required = 0u;
    int result = ::getenv_s(&required, slot.buffer.data(), slot.buffer.size(), name);
    if (required > slot.buffer.size()) {
        // ERANGE: grow to the exact byte count (including the terminator) and
        // read again. Values are short in practice; this only covers scripts.
        slot.buffer.resize(required);
        result = ::getenv_s(&required, slot.buffer.data(), slot.buffer.size(), name);
    }
    if (result != 0 || required == 0u) return nullptr;
    return slot.buffer.data();
#else
    return std::getenv(name);
#endif
}

// True when the variable exists in the environment. An empty value still
// counts as present, which preserves the historical `!= nullptr` contract.
[[nodiscard]] inline bool env_present(const char *name) noexcept {
    return env_value(name) != nullptr;
}

} // namespace tow1
