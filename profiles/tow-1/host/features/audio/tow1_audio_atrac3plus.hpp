#pragma once

#include "psprecomp/runtime.hpp"
#include "tow1_atrac_stream.hpp"

#include <cstdint>
#include <memory>
#include <unordered_map>

// sceAtrac3plus feature for ToW1.
//
// What the game does here
// -----------------------
// In-game BGM and voice use the PSP sceAtrac3plus library. The guest passes a
// whole RIFF/AT3 image already resident in guest memory to
// sceAtracSetDataAndGetID; this feature opens a tow1::Atrac3Stream over a host
// copy of those bytes and hands back a monotonically increasing stream ID.
// Later imports decode interleaved stereo s16 frames into the guest output
// buffer, report the total/loop sample range, change the loop count, or release
// the stream.
//
// Guest memory this feature reads/writes
// -------------------------------------
//   sceAtracSetDataAndGetID: a0 = guest AT3/RIFF image address, a1 = byte size.
//   sceAtracDecodeData: a0 = ID, a1 = output buffer (up to 2048 stereo frames
//     = 8192 bytes; left untouched if null/outside guest memory), a2 = samples
//     decoded out (u32), a3 = end flag out (u32: 1 at stream end), t0 = loop
//     count out (u32: 0xFFFFFFFF = all data in memory / resident image).
//   sceAtracGetSoundSample: a1 = total samples, a2 = loop start, a3 = loop end.
//   sceAtracSetLoopNum: a1 = loop count (-1 infinite, 0 once, >0 extra loops).
//
// Missing IDs return the PSP "not found" error code 0x80630003.
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_ATRAC_DIAG=1
//       Log set-data/stream properties, decode queries, loop changes and
//       releases.
namespace tow1::features::audio_atrac3plus {

class Atrac3PlusFeature {
public:
    Atrac3PlusFeature() = default;
    Atrac3PlusFeature(const Atrac3PlusFeature &) = delete;
    Atrac3PlusFeature &operator=(const Atrac3PlusFeature &) = delete;

    // Registers all sceAtrac3plus NID handlers. Must be called once before run.
    void register_hle(psprecomp::Runtime &runtime);

private:
    // True when PSPRECOMP_TOW1_ATRAC_DIAG is set.
    [[nodiscard]] static bool diag_enabled();

    // One guest stream record: the FFmpeg-backed ATRAC3 stream and whether its
    // end has been reported (currently informational; kept for parity with the
    // original per-stream slot).
    struct AtracSlot {
        std::unique_ptr<tow1::Atrac3Stream> stream;
        bool end_reported{};
    };

    // Active guest stream ID -> decoder. IDs start at 0 and increase
    // monotonically (freed IDs are not reused).
    std::unordered_map<std::int32_t, AtracSlot> streams_;
    // Next stream ID to hand out from sceAtracSetDataAndGetID.
    std::int32_t next_id_ = 0;
};

} // namespace tow1::features::audio_atrac3plus
