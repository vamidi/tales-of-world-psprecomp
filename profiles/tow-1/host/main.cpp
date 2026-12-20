#include "tow1_bootstrap.hpp"
#include "tow1_env.hpp"
#include "psprecomp/common.hpp"

#include <cstdlib>
#include <filesystem>
#include <exception>
#include <iostream>

// Windows entry point.  Usage:
//   Tow1Native [eboot] [game_root] [max_dispatches]
// When no dispatch cap argument is given, PSPRECOMP_MAX_DISPATCHES overrides
// the profile default (see tow1_bootstrap.cpp).
int main(int argc, char **argv) {
    const std::filesystem::path executable = argc > 1
        ? std::filesystem::path(argv[1])
        : std::filesystem::path("profiles/tow-1/game/eboot.dec");
    const std::filesystem::path game_root = argc > 2
        ? std::filesystem::path(argv[2])
        : std::filesystem::path("profiles/tow-1/game/root");
    std::uint64_t max_dispatches = 0u;
    try {
        max_dispatches = argc > 3
            ? tow1::parse_dispatches(argv[3])
            : tow1::parse_dispatches(tow1::env_value("PSPRECOMP_MAX_DISPATCHES"));
    } catch (const std::exception &e) {
        std::cerr << "Tow1Native error: " << e.what() << "\n";
        return 1;
    }
    return tow1::run(executable, game_root, max_dispatches);
}
