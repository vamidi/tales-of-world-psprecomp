#include "tow3_ge_clut.hpp"

#include "tow3_env.hpp"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <iostream>

namespace tow3 {
namespace {

constexpr std::uint32_t kClutAddrMask = 0x00FFFFF0u;
constexpr std::uint32_t kClutUpperMask = 0x0F000000u;
constexpr std::uint32_t kClutBlockBytes = 32u;
constexpr std::uint32_t kMaxClutBlocks = 64u;

std::uint32_t data24(std::uint32_t command) noexcept {
    return command & 0x00FFFFFFu;
}

} // namespace

std::uint32_t ge_clut_address(const GeCommandWords &commands) noexcept {
    return (data24(commands[0xB0u]) & kClutAddrMask) |
           ((data24(commands[0xB1u]) << 8u) & kClutUpperMask);
}

std::uint32_t ge_clut_load_bytes(const GeCommandWords &commands) noexcept {
    const std::uint32_t encoded = data24(commands[kGeCommandLoadClut]);
    // The hardware uses 0x3F at most; 0x40 is accepted by PPSSPP for a title
    // that supplies an oversized palette. Clamp the result to GE CLUT size.
    const std::uint32_t blocks =
        ((encoded & 0x7Fu) == 0x40u) ? 0x40u : (encoded & 0x3Fu);
    return std::min(blocks * kClutBlockBytes,
                    static_cast<std::uint32_t>(kGeClutByteCapacity));
}

void GeClutState::reset() noexcept {
    if (revision_ != 0u || std::any_of(bytes_.begin(), bytes_.end(),
                                       [](std::uint8_t byte) { return byte != 0u; })) {
        bytes_.fill(0u);
        ++revision_;
    }
}

void GeClutState::load_from_ge(psprecomp::GuestMemory &memory,
                               const GeCommandWords &commands) noexcept {
    const std::uint32_t requested = ge_clut_load_bytes(commands);
    if (requested == 0u) return;

    const std::uint32_t source = ge_clut_address(commands);
    std::uint32_t valid = 0u;
    if (source != 0u && memory.contains(source, requested)) {
        valid = requested;
    } else if (source != 0u) {
        while (valid < requested && memory.contains(source + valid, 1u)) ++valid;
    }

    std::array<std::uint8_t, kGeClutByteCapacity> next = bytes_;
    if (valid != 0u) {
        if (const std::uint8_t *pixels = memory.raw_pointer(source, valid);
            pixels != nullptr) {
            std::memcpy(next.data(), pixels, valid);
        } else {
            valid = 0u;
        }
    }
    std::fill(next.begin() + static_cast<std::ptrdiff_t>(valid),
              next.begin() + static_cast<std::ptrdiff_t>(requested),
              std::uint8_t{0u});

    if (tow3::env_present("PSPRECOMP_TOW3_GE_CLUT_DIAG")) {
        std::cerr << "[tow3-clut] addr=0x" << std::hex << source
                  << " cmd=0x" << data24(commands[kGeCommandLoadClut])
                  << " requested=" << std::dec << requested
                  << " valid=" << valid << " head=";
        for (std::uint32_t i = 0u; i < 8u && i < requested; ++i)
            std::cerr << std::hex << std::setw(2) << std::setfill('0')
                      << static_cast<unsigned>(next[i]);
        std::cerr << std::dec << std::endl;
    }

    if (next != bytes_) {
        bytes_ = next;
        ++revision_;
    }
}

} // namespace tow3
