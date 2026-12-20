#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>

// Title-agnostic pad/analog injection and the "press a button to start"
// feature for Tales of the World 2.
//
// The game reads input through sceCtrlReadBufferPositive. This module builds
// the returned SceCtrlData from three sources, OR-ed together:
//   1. the live keyboard/gamepad buttons owned by the window presenter,
//   2. an optional deterministic pad script (PSPRECOMP_TOW2_PAD_SCRIPT),
//   3. the periodic Start+Cross auto-press helper (PSPRECOMP_TOW2_PRESS_START).
// The analog stick has its own optional script (PSPRECOMP_TOW2_PAD_ANALOG).
//
// Keeping this in its own feature module means the title screen can be driven
// to "press Start to begin" without changing the HLE controller contract.
namespace tow2::features::pad_input {

// Returns the current PSP button mask (SceCtrlData::Buttons layout):
//   0x0001 Select, 0x0008 Start, 0x0010 Up, 0x0020 Right, 0x0040 Down,
//   0x0080 Left, 0x0100 L, 0x0200 R, 0x1000 Triangle, 0x2000 Circle,
//   0x4000 Cross, 0x8000 Square.
// `now_us` is the guest scheduler clock used to evaluate scripted holds and
// the periodic Start+Cross press.
std::uint32_t injected_pad_mask(std::uint64_t now_us);

// Returns the packed SceCtrlData analog fields for the left stick:
// bits 0-7 = LX, bits 8-15 = LY, bits 16-23 = unused right X = 0x80,
// bits 24-31 = unused right Y = 0x80. 0x80 is neutral on both axes; Y grows
// downward (0x00 is up, 0xFF is down).
std::uint32_t injected_analog(std::uint64_t now_us);

// Installs the diagnostic override at 0x08A61D94 (the shared menu button-state
// getter) when PSPRECOMP_TOW2_INPUT_GET_DIAG is set. `now_us` supplies guest
// time for the trace timestamps; the framework owns the scheduler, so it is
// passed in rather than reached from this module.
void register_overrides(psprecomp::Runtime &runtime, std::uint64_t (*now_us)());

} // namespace tow2::features::pad_input
