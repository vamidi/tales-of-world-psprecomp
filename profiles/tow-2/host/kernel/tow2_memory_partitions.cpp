// Guest memory partition arena implementation for the tow-2 profile.
#include "tow2_memory_partitions.hpp"

#include <algorithm>

namespace tow2 {

namespace {
constexpr std::uint32_t kAlignment = 0x100u;
constexpr std::uint32_t kNoMemoryError = 0x80020190u;

std::uint32_t align_up(std::uint32_t value, std::uint32_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}
} // namespace

void MemoryPartitions::reset(std::uint32_t user_arena_start) {
    next_uid_ = 0x100;
    next_address_ = align_up(user_arena_start, kAlignment);
    blocks_.clear();
}

MemoryPartitions::Allocation MemoryPartitions::allocate(
    psprecomp::Runtime &runtime, std::uint32_t requested_size,
    std::uint32_t stack_top, std::string name) {
    Allocation result{};
    const std::uint32_t aligned_size = align_up(requested_size, kAlignment);
    const std::uint32_t address = align_up(next_address_, kAlignment);
    if (aligned_size == 0u ||
        !runtime.memory().contains(address, aligned_size) ||
        address + aligned_size > stack_top) {
        result.error = kNoMemoryError;
        return result;
    }
    runtime.memory().zero(address, aligned_size);
    const std::int32_t uid = next_uid_++;
    blocks_.emplace(uid, Block{std::move(name), address, aligned_size});
    next_address_ = address + aligned_size;
    result.uid = uid;
    result.address = address;
    result.size = aligned_size;
    return result;
}

std::uint32_t MemoryPartitions::reserve_anonymous(psprecomp::Runtime &runtime,
                                                  std::uint32_t size,
                                                  std::uint32_t stack_top) {
    const std::uint32_t address = align_up(next_address_, kAlignment);
    if (size == 0u || address + size > stack_top ||
        !runtime.memory().contains(address, size)) {
        return 0u;
    }
    runtime.memory().zero(address, size);
    next_address_ = address + size;
    return address;
}

const MemoryPartitions::Block *MemoryPartitions::find(std::int32_t uid) const {
    const auto block = blocks_.find(uid);
    return block == blocks_.end() ? nullptr : &block->second;
}

bool MemoryPartitions::free_block(std::int32_t uid) {
    return blocks_.erase(uid) == 1u;
}

std::uint32_t MemoryPartitions::max_free_size(std::uint32_t stack_top) const {
    const std::uint32_t low = align_up(next_address_, kAlignment);
    const std::uint32_t high = stack_top & ~0xFFu;
    return high > low ? high - low : 0u;
}

} // namespace tow2
