#include "tow1_bootstrap.hpp"
#include "nx_platform.hpp"

#include <cstdint>
#include <filesystem>
#include <limits>

// Nintendo Switch entry point.  The executable is built as Tow1NX.nro and runs
// from the Homebrew Menu (title takeover recommended for the memory profile).
int main(int argc, char **argv) {
    tow1::nx::init();

    std::filesystem::path executable =
        std::filesystem::path(tow1::nx::root_dir()) / "game" / "eboot.dec";
    std::filesystem::path game_root =
        std::filesystem::path(tow1::nx::root_dir()) / "game" / "root";
    if (argc > 1) executable = std::filesystem::path(argv[1]);
    if (argc > 2) game_root = std::filesystem::path(argv[2]);

    // The runtime treats 0 as an empty budget; use the largest representable
    // cap to mean "run until the guest stops" on hardware.
    const std::uint64_t max_dispatches =
        std::numeric_limits<std::uint64_t>::max();
    const int code = tow1::run(executable, game_root, max_dispatches);
    tow1::nx::exit_now(code);
}
