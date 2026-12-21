#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>

// sceGe_user HLE feature for Tales of the World: Radiant Mythology 3.
//
// Registers the GE list queue, sync, callback and EDRAM queries and forwards
// list work to the tow-3 GE interpreter (tow3_ge.cpp). The finish callback is
// invoked through an isolated AOT call after sync/draw-sync, matching the
// guest render loop's expectation.
namespace tow3::features::ge_hle {

class GeHleFeature {
public:
    GeHleFeature() = default;
    GeHleFeature(const GeHleFeature &) = delete;
    GeHleFeature &operator=(const GeHleFeature &) = delete;

    // Installs the sceGe_user NID handlers. Must be called once before run.
    void register_hle(psprecomp::Runtime &runtime);

private:
    struct CallbackState {
        std::uint32_t function = 0u;
        std::uint32_t argument = 0u;
        bool running = false;
        std::uint64_t calls = 0u;
    };

    void fire_finish_callback(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx);

    CallbackState callback_{};
};

} // namespace tow3::features::ge_hle
