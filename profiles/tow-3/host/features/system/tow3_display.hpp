#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"

#include <cstdint>
#include <functional>

// sceDisplay HLE feature for Tales of the World: Radiant Mythology 3.
//
// Owns the guest display state (mode, framebuffer address/stride/format), the
// presented-frame counter and the display HLE contracts. Present-time work of
// other features is supplied through DisplayCallbacks so this class does not
// depend on them.
namespace tow3::features::display {

struct DisplayCallbacks {
    // Invoked once per presented framebuffer (diagnostics, audio, skit).
    std::function<void(psprecomp::Runtime &)> on_present;
    // Invoked once per presented framebuffer with the HLE context (field).
    std::function<void(psprecomp::Runtime &, psprecomp::AllegrexContext &)>
        on_present_with_context;
    // Invoked from sceDisplayGetVcount with the current vblank count.
    std::function<void(psprecomp::Runtime &, const psprecomp::AllegrexContext &,
                       std::uint32_t)>
        on_vcount;
};

class DisplayFeature {
public:
    explicit DisplayFeature(Scheduler &scheduler);
    DisplayFeature(const DisplayFeature &) = delete;
    DisplayFeature &operator=(const DisplayFeature &) = delete;

    // Installs the sceDisplay NID handlers. Must be called once before run.
    void register_hle(psprecomp::Runtime &runtime,
                      const DisplayCallbacks &callbacks);

    std::uint64_t present_count() const { return present_count_; }
    const std::uint64_t &present_count_ref() const { return present_count_; }

    std::uint32_t framebuffer() const { return framebuffer_; }
    std::uint32_t framebuffer_stride() const { return framebuffer_stride_; }
    std::uint32_t framebuffer_format() const { return framebuffer_format_; }

private:
    void set_mode(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void set_frame_buffer(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);
    void wait_vblank(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void get_vcount(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void get_frame_per_sec(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);
    void get_frame_buffer(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);

    Scheduler &scheduler_;
    DisplayCallbacks callbacks_{};
    std::uint32_t display_mode_ = 0u;
    std::uint32_t width_ = 480u;
    std::uint32_t height_ = 272u;
    std::uint32_t framebuffer_ = 0u;
    std::uint32_t framebuffer_stride_ = 0u;
    std::uint32_t framebuffer_format_ = 0u;
    std::uint64_t present_count_ = 0u;
};

} // namespace tow3::features::display
