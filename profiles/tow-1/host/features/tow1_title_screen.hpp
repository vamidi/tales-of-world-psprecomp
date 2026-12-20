#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>

// Title-screen feature for Tales of the World: Radiant Mythology (tow-1).
//
// What the game does here
// -----------------------
// The guest drives the title screen itself: after the opening movie ends the
// title task loads `title.arc` (title textures/PPT assets), sets up the title
// renderer and waits for the player's Start/Cross input. In the native port the
// title path is already generated AOT code; this feature owns the host-side
// models and diagnostics that let it run and be inspected:
//
//   * the PPT (title background palette/texture) host upload diagnostic and
//     the title renderer/loader hook probes (PPT_DIAG/PPT_UPLOAD/...),
//   * the title-node visibility force used by the title transition probes,
//   * the title GE diagnostic gate shared with tow1_ge.cpp/ge_renderer.cpp,
//   * the shutdown transition dump of the title task/GE/texture/archive state,
//   * the title state documentation below.
//
// Guest memory this feature interprets
// -----------------------------------
//   0x08DB61D0  pointer to the active title object (non-zero once the title
//               state is active; zero during the opening movie). Also read by
//               the HLE display wait module wakeup and scheduler diagnostics.
//   0x08D42228  task object pointer (first field of the task/queue area at
//               0x08D42228..; 0x08D42224 holds the task queue head pointer).
//   task+60     sentinel head of the task's intrusive node list.
//   node+8      element pointer stored in a list node.
//   element+48  visibility object pointer (vis+4 is its visible byte).
//   0x08FD45C0  0x40000-byte title PPT texture (CLUT8, PS2-style 16x8 blocks).
//   0x08FF4400  0x400-byte title PPT palette / CLUT (RGBA entries).
//   0x08EA0700  PPT texture object buffer dump window.
//   0x08E97600 / 0x08E98160 / 0x09FEF900 / 0x08BAE750
//               title sprite/asset object dump windows.
//   0x09C60000  title archive buffer dump window.
//   0x08E0F740  0x200-byte title GE display list dump window.
//   title.arc entries: a 480x270 PPT surface starts at object+0x10 (w/h),
//   object+0x1C cfile pointer, cfile+0x0C archive base, cfile+0x8C path
//   string; the PPT data begins at archive+0x200 (or +0x43000 for 272-high).
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_TITLE_GE=1
//       Log title-frame GE list/primitive/vertex diagnostics once
//       post-OSK present count exceeds 3600.
//   PSPRECOMP_TOW1_FORCE_TITLE_NODE=1
//       Force the first title list element's visible byte (vis+4) to 1.
//   PSPRECOMP_TOW1_TRANSITION_DUMP=1
//       At shutdown dump the title task queue, GE list, texture, sprite
//       objects, CLUT, archive buffer and title.arc/BNG candidates.
//   PSPRECOMP_TOW1_PPT_DIAG=1
//       Trace title PPT open/load/upload/render guest calls and object state.
//   PSPRECOMP_TOW1_PPT_UPLOAD=1
//       Host-side upload of the decompressed title.arc PPT surface into the
//       guest texture/CLUT buffers (and periodic BNG scan).
//   PSPRECOMP_TOW1_PPT_SOLID=1
//       With PPT_UPLOAD, fill the texture with red for visibility tests.
//   PSPRECOMP_TOW1_PPT_SUBOBJ=1
//       Render the remembered PPT object+4 sub-object instead of a0.
//   PSPRECOMP_TOW1_PPT_SWAP=1
//       Swap a0/a1 when the 480x270/512x272 surface argument is uploaded.
//   PSPRECOMP_TOW1_PPT_INIT=1
//       Copy the texture slot into an empty palette slot on upload init.
//   PSPRECOMP_TOW1_PPT_SELF=1
//       Store the surface object at object+4 when its size matches.
//
// The feature never changes guest state unless one of these diagnostics or
// models is enabled, so default runs stay deterministic.
namespace tow1::features::title_screen {

class TitleScreenFeature {
public:
    TitleScreenFeature() = default;
    TitleScreenFeature(const TitleScreenFeature &) = delete;
    TitleScreenFeature &operator=(const TitleScreenFeature &) = delete;

    // Installs the optional title PPT diagnostic hooks (PPT_DIAG/PPT_SUBOBJ/
    // PPT_UPLOAD) as runtime pre-dispatch / pre-chained / post-chained hooks.
    // Must be called once from tow1::register_hle before Runtime::run.
    void register_hle(psprecomp::Runtime &runtime);

    // True when PSPRECOMP_TOW1_TITLE_GE is set. Shared by tow1_ge.cpp and
    // ge_renderer.cpp so the title GE diagnostic switch lives in one place.
    [[nodiscard]] static bool ge_diagnostic_enabled();

    // Force the title task's first node element visibility byte to 1 (used by
    // the FORCE_TITLE_NODE title-transition probe, without the post-OSK gate).
    static void force_title_node(psprecomp::Runtime &runtime);

    // GE-side FORCE_TITLE_NODE probe: applies the same force once the
    // post-OSK present count is past the title transition window (>3600).
    static void force_title_node_visible(psprecomp::Runtime &runtime);

    // Shutdown diagnostic for TRANSITION_DUMP: dumps the title task queue,
    // GE list, texture, sprite objects, CLUT, archive buffer and candidate
    // title.arc/BNG filename pointers. No-op when the variable is unset.
    static void dump_transition_state(psprecomp::Runtime &runtime);

private:
    // Optional PPT_SUBOBJ model: when the title renderer enters FUN_08B0F7B0
    // with a0 = sprite object, substitute the remembered PPT object+4.
    void ppt_subobj_pre_dispatch(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx,
                                 std::uint32_t dispatch_pc,
                                 std::int32_t thread_uid);
    static void ppt_subobj_pre_dispatch_entry(psprecomp::Runtime &runtime,
                                              psprecomp::AllegrexContext &ctx,
                                              std::uint32_t dispatch_pc,
                                              std::int32_t thread_uid);

    // Optional PPT_UPLOAD periodic scan for the decompressed title.arc BNG
    // PPT block in guest RAM (EZBIND header at +0, "BNG_for_" at +0x110).
    void ppt_upload_pre_dispatch(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx,
                                 std::uint32_t dispatch_pc,
                                 std::int32_t thread_uid);
    static void ppt_upload_pre_dispatch_entry(psprecomp::Runtime &runtime,
                                              psprecomp::AllegrexContext &ctx,
                                              std::uint32_t dispatch_pc,
                                              std::int32_t thread_uid);

    // Optional PPT_DIAG call probes around the title's synchronous open wrapper
    // (0x08AC5B70), sprite renderers/upload/init/load routines.
    void ppt_pre_chained(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx,
                         std::uint32_t target_pc,
                         std::uint32_t native_depth);
    static void ppt_pre_chained_entry(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx,
                                      std::uint32_t target_pc,
                                      std::uint32_t native_depth);

    void ppt_post_chained(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx,
                          std::uint32_t target_pc,
                          std::uint32_t native_depth);
    static void ppt_post_chained_entry(psprecomp::Runtime &runtime,
                                       psprecomp::AllegrexContext &ctx,
                                       std::uint32_t target_pc,
                                       std::uint32_t native_depth);

    // Host-side upload of the decompressed title PPT surface into the guest
    // texture/CLUT buffers. `base` points at the guest PPT asset block; the
    // surface sits at base+0x20 and the palette at base+0x1FE30.
    bool upload_ppt_data(psprecomp::Runtime &rt, std::uint32_t base,
                         const char *which);

    // Probe a title PPT object, locate its title.arc source and upload its
    // surface. Only 480x270 objects whose cfile path contains "title.arc"
    // are accepted.
    bool upload_title_ppt(psprecomp::Runtime &rt, std::uint32_t object,
                          const char *which);

    // Last PPT surface object seen by the title PPT loader hook (0 before the
    // first observed load). Consumer of PPT_SUBOBJ and PPT_UPLOAD.
    std::uint32_t last_ppt_object_ = 0u;

    // Instance serving the captureless runtime hook adapters below (the
    // runtime stores plain function pointers, not capturing lambdas).
    static TitleScreenFeature *s_active_;
};

} // namespace tow1::features::title_screen
