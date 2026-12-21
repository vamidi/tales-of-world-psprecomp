#include "tow3_display.hpp"

#include "tow3_ge.hpp"
#include "psprecomp/common.hpp"

namespace tow3::features::display {
namespace {

constexpr std::uint32_t kFrameTimeUs = 16683u;

} // namespace

DisplayFeature::DisplayFeature(Scheduler &scheduler) : scheduler_(scheduler) {}

void DisplayFeature::register_hle(psprecomp::Runtime &runtime,
                                  const DisplayCallbacks &callbacks) {
    callbacks_ = callbacks;

    runtime.register_hle("sceDisplay", 0x0E20F177u, // sceDisplaySetMode
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            set_mode(rt, ctx);
        });
    runtime.register_hle("sceDisplay", 0x289D82FEu, // sceDisplaySetFrameBuf
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            set_frame_buffer(rt, ctx);
        });
    for (const std::uint32_t nid : {0x36CDFADEu, 0x46F186C3u, 0x8EB9EC49u,
                                    0x984C27E7u}) {
        // WaitVblankStart/CB and WaitVblank/CB all advance one frame time.
        runtime.register_hle("sceDisplay", nid,
            [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
                wait_vblank(rt, ctx);
            });
    }
    runtime.register_hle("sceDisplay", 0x9C6EAAD7u, // sceDisplayGetVcount
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_vcount(rt, ctx);
        });
    runtime.register_hle("sceDisplay", 0xDBA6C4C4u, // sceDisplayGetFramePerSec
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_frame_per_sec(rt, ctx);
        });
    runtime.register_hle("sceDisplay", 0xEEDA2E54u, // sceDisplayGetFrameBuf
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_frame_buffer(rt, ctx);
        });
}

void DisplayFeature::set_mode(psprecomp::Runtime &,
                              psprecomp::AllegrexContext &ctx) {
    display_mode_ = ctx.gpr[4];
    width_ = ctx.gpr[5];
    height_ = ctx.gpr[6];
    ctx.set_gpr(2, 0u);
}

void DisplayFeature::set_frame_buffer(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx) {
    framebuffer_ = ctx.gpr[4];
    framebuffer_stride_ = ctx.gpr[5];
    framebuffer_format_ = ctx.gpr[6];
    ++present_count_;
    if (callbacks_.on_present) callbacks_.on_present(runtime);
    if (callbacks_.on_present_with_context)
        callbacks_.on_present_with_context(runtime, ctx);
    tow3::ge_set_framebuffer(runtime, framebuffer_, framebuffer_stride_,
                             framebuffer_format_);
    ctx.set_gpr(2, 0u);
}

void DisplayFeature::wait_vblank(psprecomp::Runtime &,
                                 psprecomp::AllegrexContext &ctx) {
    scheduler_.advance_time(kFrameTimeUs);
    ctx.set_gpr(2, 0u);
}

void DisplayFeature::get_vcount(psprecomp::Runtime &runtime,
                                psprecomp::AllegrexContext &ctx) {
    const std::uint32_t vcount =
        static_cast<std::uint32_t>(scheduler_.now_us() / kFrameTimeUs);
    if (callbacks_.on_vcount) callbacks_.on_vcount(runtime, ctx, vcount);
    ctx.set_gpr(2, vcount);
}

void DisplayFeature::get_frame_per_sec(psprecomp::Runtime &,
                                       psprecomp::AllegrexContext &ctx) {
    ctx.fpr[0] = 59.94f;
    ctx.set_gpr(2, 0u);
}

void DisplayFeature::get_frame_buffer(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx) {
    if (ctx.gpr[4] != 0u && runtime.memory().contains(ctx.gpr[4], 4u))
        runtime.memory().store32(ctx.gpr[4], framebuffer_);
    if (ctx.gpr[5] != 0u && runtime.memory().contains(ctx.gpr[5], 4u))
        runtime.memory().store32(ctx.gpr[5], framebuffer_stride_);
    if (ctx.gpr[6] != 0u && runtime.memory().contains(ctx.gpr[6], 4u))
        runtime.memory().store32(ctx.gpr[6], framebuffer_format_);
    ctx.set_gpr(2, 0u);
}

} // namespace tow3::features::display
