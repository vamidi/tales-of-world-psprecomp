#include "tow3_bootstrap.hpp"
#include "tow3_env.hpp"

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>

// Windows entry point.  Usage:
//   Tow3Native [eboot] [game_root] [max_dispatches]
int main(int argc, char **argv) {
    const std::filesystem::path executable = argc > 1
        ? std::filesystem::path(argv[1])
        : std::filesystem::path("profiles/tow-3/game/NPJH50353_EBOOT.BIN");
    const std::filesystem::path game_root = argc > 2
        ? std::filesystem::path(argv[2])
        : std::filesystem::path("profiles/tow-3/game/root");
    std::uint64_t max_dispatches = 0u;
    try {
        max_dispatches = argc > 3
            ? tow3::parse_dispatches(argv[3])
            : tow3::parse_dispatches(tow3::env_value("PSPRECOMP_MAX_DISPATCHES"));
    } catch (const std::exception &e) {
        std::cerr << "Tow3Native error: " << e.what() << "\n";
        return 1;
    }
    return tow3::run(executable, game_root, max_dispatches);
}
