#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>

namespace tow3 {

// Registers every tow-3 HLE feature on the runtime before it starts. The
// implementation is a composition root: each domain lives in its own feature
// class under host/features/ and own its HLE contracts.
void register_hle(psprecomp::Runtime &runtime, std::uint32_t user_arena_start);

// Installs generated-function overrides after the AOT registry is registered.
void register_overrides(psprecomp::Runtime &runtime);

// Prints the shutdown scheduler/kernel state.
void report_threads();

} // namespace tow3
