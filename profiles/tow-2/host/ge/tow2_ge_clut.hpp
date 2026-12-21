#pragma once

#include "psprecomp/guest_memory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

// The PSP GE does not read palette entries from guest RAM at draw time.
// GE_CMD_LOADCLUT copies a palette snapshot into the GE's internal CLUT memory;
// later guest writes to the source buffer do not change that snapshot. This
// class owns that 1 KiB internal palette so the renderer can sample exactly
// what the GE loaded instead of re-reading a buffer the guest may have reused.
namespace tow2 {

constexpr std::size_t kGeCommandCount = 256u;
constexpr std::size_t kGeClutByteCapacity = 1024u;
constexpr std::uint8_t kGeCommandLoadClut = 0xC4u;

using GeCommandWords = std::array<std::uint32_t, kGeCommandCount>;

// Decode the CLUT source address from CLUTADDR (0xB0) and CLUTADDRUPPER
// (0xB1). The low 4 bits of CLUTADDR are ignored by the GE.
[[nodiscard]] std::uint32_t ge_clut_address(const GeCommandWords &commands) noexcept;

// Number of palette bytes transferred by the last GE_CMD_LOADCLUT command:
// up to 63 32-byte blocks, plus PPSSPP's compatibility allowance for the 0x40
// encoding used by a few titles. The GE's internal CLUT holds at most 1 KiB.
[[nodiscard]] std::uint32_t ge_clut_load_bytes(const GeCommandWords &commands) noexcept;

class GeClutState {
public:
    GeClutState() noexcept { reset(); }

    // Clears the internal palette. Used on GE reset before any LOADCLUT.
    void reset() noexcept;

    // Executes the current GE_CMD_LOADCLUT register state against guest
    // memory. Entries outside the transferred range keep their previous value,
    // as on the GE; an invalid source zero-fills the requested range.
    void load_from_ge(psprecomp::GuestMemory &memory,
                      const GeCommandWords &commands) noexcept;

    [[nodiscard]] const std::uint8_t *bytes() const noexcept { return bytes_.data(); }
    [[nodiscard]] std::uint32_t revision() const noexcept { return revision_; }

private:
    std::array<std::uint8_t, kGeClutByteCapacity> bytes_{};
    std::uint32_t revision_{0u};
};

} // namespace tow2
