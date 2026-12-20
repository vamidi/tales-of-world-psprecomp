#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>

namespace tow2 {

// Runs one guest (AOT) routine synchronously in the caller's Allegrex context
// without going through the HLE thread scheduler.
//
// How it works:
//   * `ctx.pc` is set to `entry`, and `ra` ($31) is set to `return_sentinel`.
//     The sentinel is an address that is never registered as guest code, so
//     the loop stops when the routine executes `jr ra`.
//   * Each step calls Runtime::invoke_isolated_aot(), which decodes/dispatches
//     exactly the instruction at ctx.pc and updates ctx.
//   * On a guest fault or an unregistered PC the routine prints a recent-PC
//     ring and the argument registers, then returns false.
//   * `max_steps` bounds misbehaving routines; hitting it is also a failure.
//
// `tag` only labels the diagnostic lines (e.g. "scene-start", "qdata-load").
// Callers are expected to give the routine its own scratch stack by lowering
// `ctx.gpr[29]` first; this helper does not touch sp.
bool run_isolated_aot(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx,
                      std::uint32_t entry,
                      std::uint32_t return_sentinel,
                      int max_steps,
                      const char *tag);

} // namespace tow2
