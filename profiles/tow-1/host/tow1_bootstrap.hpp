#pragma once

#include <cstdint>
#include <filesystem>

// Shared bootstrap used by the Windows and Nintendo Switch executables.  It
// owns the PSP ELF load, HLE registration, generated-function registration and
// the runtime loop; only the executable location and dispatch cap differ.
namespace tow1 {

// Parses the dispatch cap text (decimal or 0x-prefixed). Empty/null returns
// the profile default; invalid or zero text throws psprecomp::Error.
std::uint64_t parse_dispatches(const char *text);

// Loads the guest ELF, registers HLE + generated functions, arms the optional
// diagnostics and runs the runtime until max_dispatches or guest stop.
// Returns 0 when the guest stopped cleanly, 4 on a runtime stop reason and 1
// on a host bootstrap error.
int run(const std::filesystem::path &executable,
        const std::filesystem::path &game_root,
        std::uint64_t max_dispatches);

} // namespace tow1
