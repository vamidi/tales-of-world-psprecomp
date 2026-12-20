#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>

// Guest memory partition arena for the tow-2 profile.
//
// The PSP host arena grows upward from user_arena_start in 0x100-aligned
// blocks. Thread stacks grow downward from the top of user RAM and must not
// collide with this arena; callers pass the current stack top as a limit.
// The class owns the allocation table and the bump pointer; it performs no
// logging itself (HLE handlers decide when to trace allocations).
namespace tow2 {

class MemoryPartitions {
public:
    // One allocated block: UID, guest name, start address and byte size.
    struct Block {
        std::string name;
        std::uint32_t address{};
        std::uint32_t size{};
    };

    // Result of an allocation attempt. error is 0 on success or the PSP
    // SCE_KERNEL_ERROR_NO_MEMORY code (0x80020190) when the arena or the
    // memory map rejects the request.
    struct Allocation {
        std::uint32_t error{};
        std::int32_t uid{};
        std::uint32_t address{};
        std::uint32_t size{};
    };

    MemoryPartitions() = default;

    // Reset the arena for a new runtime: UIDs restart at 0x100 and the bump
    // pointer is the first 0x100-aligned address >= user_arena_start.
    void reset(std::uint32_t user_arena_start);

    // First unallocated byte of the arena (also the floor for thread stacks).
    std::uint32_t next_address() const { return next_address_; }

    // Allocate a zero-filled, 0x100-aligned block of requested_size bytes.
    // Fails when the size rounds to zero, the address range is outside guest
    // memory, or it would overlap the downward-growing thread stack region
    // (address + size > stack_top).
    Allocation allocate(psprecomp::Runtime &runtime, std::uint32_t requested_size,
                        std::uint32_t stack_top, std::string name);

    // Reserve a zero-filled unnamed scratch block (used for the title's GE
    // context). No UID or table entry is created. Returns 0 on failure.
    std::uint32_t reserve_anonymous(psprecomp::Runtime &runtime,
                                    std::uint32_t size, std::uint32_t stack_top);

    // Look up a previously allocated block by UID (nullptr when unknown).
    const Block *find(std::int32_t uid) const;

    // Free a block; returns false when the UID did not exist.
    bool free_block(std::int32_t uid);

    // Largest free span between the arena bump pointer and stack_top.
    std::uint32_t max_free_size(std::uint32_t stack_top) const;

private:
    std::int32_t next_uid_ = 0x100;
    std::uint32_t next_address_ = 0u;
    std::unordered_map<std::int32_t, Block> blocks_;
};

} // namespace tow2
