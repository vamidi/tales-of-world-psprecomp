#pragma once

#include <cstdint>
#include <filesystem>

// Shared bootstrap used by the Windows and Nintendo Switch executables.  It
// owns the PSP ELF load, HLE registration, generated-function registration and
// the runtime loop; only the executable location and dispatch cap differ.
namespace tow3 {

std::uint64_t parse_dispatches(const char *text);

int run(const std::filesystem::path &executable,
        const std::filesystem::path &game_root,
        std::uint64_t max_dispatches);

} // namespace tow3
