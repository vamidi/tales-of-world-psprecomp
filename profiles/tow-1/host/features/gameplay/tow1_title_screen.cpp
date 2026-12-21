// Title-screen feature implementation for ToW1.
//
// See tow1_title_screen.hpp for the guest memory map, PPT asset layout and
// environment knobs. The hooks here only trace or optionally model title
// rendering; default runs never invoke them.
#include "tow1_title_screen.hpp"

#include "tow1_env.hpp"
#include "tow1_window.hpp"

#include "psprecomp/common.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>

namespace tow1::features::title_screen {

bool TitleScreenFeature::ge_diagnostic_enabled() {
    static const bool enabled = tow1::env_present("PSPRECOMP_TOW1_TITLE_GE");
    return enabled;
}

// Host-side upload for the title PPT assets. The guest PPT loader leaves the
// BNG texture/palette buffers in their initialized (0xFF/black) state; this
// reconstructs the CLUT8 surface directly from the decompressed title archive
// so the title background can be inspected independently of the guest loader.
bool TitleScreenFeature::upload_ppt_data(psprecomp::Runtime &rt,
                                         std::uint32_t base, const char *which) {
    auto &memory = rt.memory();
    if (!memory.contains(base, 0x20230u)) return false;
    // PPT block layout: +0x20 source CLUT8 pixels (480*272 = 0x1FE00 bytes),
    // +0x1FE30 source palette (0x400 bytes), followed by 0x10 bytes padding.
    const std::uint8_t *src = memory.raw_pointer(base + 0x20u, 0x1FE00u);
    const std::uint8_t *pal = memory.raw_pointer(base + 0x1FE30u, 0x400u);
    auto *texture = memory.raw_pointer(0x08FD45C0u, 0x40000u);
    auto *clut = memory.raw_pointer(0x08FF4400u, 0x400u);
    if (src == nullptr || pal == nullptr || texture == nullptr || clut == nullptr)
        return false;
    constexpr std::uint32_t tex_width = 480u;
    constexpr std::uint32_t tex_height = 272u;
    constexpr std::uint32_t blocks_per_row = (tex_width + 15u) / 16u;
    // Title texture is stored CLUT8 in PS2-style 16x8 blocks (128 bytes each):
    // offset = block_row*blocks_per_row*128 + block_col*128 + row_in_block*16 + col_in_block.
    for (std::uint32_t y = 0u; y < tex_height; ++y) {
        for (std::uint32_t x = 0u; x < tex_width; ++x) {
            const std::uint32_t offset =
                ((y / 8u) * blocks_per_row + x / 16u) * 128u +
                (y & 7u) * 16u + (x & 15u);
            texture[offset] = src[y * tex_width + x];
        }
    }
    std::memcpy(clut, pal, 0x400u);
    if (tow1::env_present("PSPRECOMP_TOW1_PPT_SOLID")) {
        std::memset(texture, 1, 0x40000u);
        for (std::uint32_t i = 0u; i < 0x100u; ++i)
            std::memcpy(clut + i * 4u, "\xFF\x00\x00\xFF", 4u);
        std::cerr << "[tow1-ppt-upload] SOLID red fill\n";
    }
    std::cerr << "[tow1-ppt-upload] uploaded " << which
              << " base=" << psprecomp::hex32(base)
              << " texture=0x08FD45C0 clut=0x08FF4400\n";
    return true;
}

bool TitleScreenFeature::upload_title_ppt(psprecomp::Runtime &rt,
                                          std::uint32_t object,
                                          const char *which) {
    auto &memory = rt.memory();
    if (!memory.contains(object + 0x24u, 4u)) return false;
    const std::uint32_t width = memory.load32(object + 0x10u);
    const std::uint32_t height = memory.load32(object + 0x14u);
    std::cerr << "[tow1-ppt-upload] probe object=" << psprecomp::hex32(object)
              << " size=" << width << "x" << height << "\n";
    if (width != 480u || height != 270u) return false;
    // The PPT surface's cfile pointer is at +0x1C; its archive base is at
    // cfile+0x0C and its PSP path string (NUL terminated) at cfile+0x8C.
    const std::uint32_t cfile = memory.load32(object + 0x1Cu);
    if (!memory.contains(cfile + 0x90u, 4u)) return false;
    std::string cfile_path;
    if (memory.contains(cfile + 0x8Cu, 1u))
        cfile_path = memory.read_c_string(cfile + 0x8Cu, 160u);
    std::cerr << "[tow1-ppt-upload] candidate object=" << psprecomp::hex32(object)
              << " size=" << width << "x" << height
              << " cfile=" << psprecomp::hex32(cfile)
              << " path=\"" << cfile_path << "\"\n";
    if (cfile_path.find("title.arc") == std::string::npos) return false;
    const std::uint32_t archive = memory.load32(cfile + 0xCu);
    // 480x270 PPT data starts at archive+0x200; 272-high at archive+0x43000.
    const std::uint32_t base = archive + (height == 270u ? 0x200u : 0x43000u);
    if (!memory.contains(base, 0x20230u)) {
        std::cerr << "[tow1-ppt-upload] missing archive base="
                  << psprecomp::hex32(archive)
                  << " cfile=" << psprecomp::hex32(cfile) << "\n";
        return false;
    }
    return upload_ppt_data(rt, base, which);
}

TitleScreenFeature *TitleScreenFeature::s_active_ = nullptr;

void TitleScreenFeature::ppt_subobj_pre_dispatch(
    psprecomp::Runtime &, psprecomp::AllegrexContext &ctx,
    std::uint32_t dispatch_pc, std::int32_t) {
    if (dispatch_pc == 0x08B0F7B0u && last_ppt_object_ != 0u) {
        std::cerr << "[tow1-ppt-subobj-dispatch] object="
                  << psprecomp::hex32(last_ppt_object_)
                  << " old_a0=" << psprecomp::hex32(ctx.gpr[4]) << "\n";
        ctx.gpr[4] = last_ppt_object_ + 4u;
    }
}

void TitleScreenFeature::ppt_subobj_pre_dispatch_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t dispatch_pc, std::int32_t thread_uid) {
    if (s_active_ != nullptr)
        s_active_->ppt_subobj_pre_dispatch(runtime, ctx, dispatch_pc, thread_uid);
}

void TitleScreenFeature::ppt_upload_pre_dispatch(
    psprecomp::Runtime &rt, psprecomp::AllegrexContext &,
    std::uint32_t, std::int32_t) {
    static std::uint64_t ticks = 0u;
    static bool uploaded = false;
    if (uploaded) return;
    if ((++ticks % 5'000'000u) != 0u) return;
    auto &memory = rt.memory();
    for (std::uint32_t at = 0x08000000u; at < 0x0A000000u; at += 4u) {
        if (memory.load32(at) != 0x49425A45u) continue; // "EZBI"
        if (memory.load32(at + 4u) != 0x0000444Eu) continue; // "ND\0\0"
        if (memory.load32(at + 0x110u) != 0x5F474E42u ||
            memory.load32(at + 0x114u) != 0x5F726F66u) // "BNG_for_"
            continue;
        if (upload_ppt_data(rt, at + 0x200u, "BNG")) uploaded = true;
        return;
    }
}

void TitleScreenFeature::ppt_upload_pre_dispatch_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t dispatch_pc, std::int32_t thread_uid) {
    if (s_active_ != nullptr)
        s_active_->ppt_upload_pre_dispatch(runtime, ctx, dispatch_pc, thread_uid);
}

void TitleScreenFeature::ppt_pre_chained(
    psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
    std::uint32_t target_pc, std::uint32_t) {
    if (target_pc == 0x08AC5B70u) {
        std::string path;
        const std::uint32_t ptr = ctx.gpr[5];
        if (ptr != 0u && rt.memory().contains(ptr, 1u))
            path = rt.memory().read_c_string(ptr, 128u);
        std::cerr << "[tow1-ppt] open \"" << path << "\"\n";
    } else if (target_pc == 0x08B0F7B0u) {
        const std::uint32_t obj = ctx.gpr[4];
        std::cerr << "[tow1-render] FUN_08B0F7B0 a0=" << psprecomp::hex32(obj)
                  << " [a0]=" << psprecomp::hex32(rt.memory().load32(obj))
                  << " [a0+4]=" << psprecomp::hex32(rt.memory().load32(obj + 4u))
                  << " [a0+20]=" << psprecomp::hex32(rt.memory().load32(obj + 0x20u))
                  << "\n";
        if (tow1::env_present("PSPRECOMP_TOW1_PPT_SUBOBJ") &&
            last_ppt_object_ != 0u) {
            std::cerr << "[tow1-ppt-subobj] object="
                      << psprecomp::hex32(last_ppt_object_)
                      << " old_a0=" << psprecomp::hex32(ctx.gpr[4]) << "\n";
            ctx.gpr[4] = last_ppt_object_ + 4u;
        }
    } else if (target_pc == 0x08B0C7A4u) {
        const std::uint32_t obj = ctx.gpr[4];
        std::cerr << "[tow1-render] FUN_08B0C7A4 a0=" << psprecomp::hex32(obj)
                  << " [a0]=" << psprecomp::hex32(rt.memory().load32(obj)) << "\n";
    } else if (target_pc == 0x08B0CA9Cu) {
        // Optional argument swap for 480x270/512x272 surfaces, then optional
        // palette-slot initialization and host upload.
        if (tow1::env_present("PSPRECOMP_TOW1_PPT_SWAP")) {
            const std::uint32_t a0 = ctx.gpr[4];
            const std::uint32_t a1 = ctx.gpr[5];
            if (a0 != 0u && a1 != 0u &&
                rt.memory().contains(a1 + 0x48u, 4u)) {
                const std::uint32_t w = rt.memory().load32(a1 + 0x40u);
                const std::uint32_t h = rt.memory().load32(a1 + 0x44u);
                if ((w == 480u || w == 512u) && (h == 270u || h == 272u)) {
                    ctx.gpr[4] = a1;
                    ctx.gpr[5] = a0;
                }
            }
        }
        const std::uint32_t file = ctx.gpr[4];
        if (tow1::env_present("PSPRECOMP_TOW1_PPT_INIT") &&
            file != 0u && rt.memory().contains(file + 0x28u, 4u)) {
            const std::uint32_t texture = rt.memory().load32(file + 0x20u);
            const std::uint32_t palette = rt.memory().load32(file + 0x24u);
            if (palette == 0u && texture != 0u) {
                rt.memory().store32(file + 0x24u, texture);
                std::cerr << "[tow1-ppt-init] initialized palette slot on "
                          << psprecomp::hex32(file)
                          << " -> " << psprecomp::hex32(texture) << "\n";
            }
        }
        if (tow1::env_present("PSPRECOMP_TOW1_PPT_UPLOAD"))
            upload_title_ppt(rt, file, "BNG");
        std::cerr << "[tow1-ppt] upload file=" << psprecomp::hex32(file)
                  << " sprite=" << psprecomp::hex32(ctx.gpr[5]);
        if (file != 0u && rt.memory().contains(file + 0x44u, 8u)) {
            std::cerr << " vt=" << psprecomp::hex32(rt.memory().load32(file))
                      << " w=" << psprecomp::hex32(rt.memory().load32(file + 0x40u))
                      << " h=" << psprecomp::hex32(rt.memory().load32(file + 0x44u))
                      << " +0x10=" << psprecomp::hex32(rt.memory().load32(file + 0x10u))
                      << " +0x14=" << psprecomp::hex32(rt.memory().load32(file + 0x14u))
                      << " +0x20=" << psprecomp::hex32(rt.memory().load32(file + 0x20u))
                      << " +0x24=" << psprecomp::hex32(rt.memory().load32(file + 0x24u));
        }
        std::cerr << "\n";
    } else if (target_pc == 0x08B0F57Cu) {
        const std::uint32_t object = ctx.gpr[4];
        last_ppt_object_ = object;
        if (tow1::env_present("PSPRECOMP_TOW1_PPT_SELF") &&
            object != 0u && rt.memory().contains(object + 0x18u, 4u)) {
            const std::uint32_t w = rt.memory().load32(object + 0x10u);
            const std::uint32_t h = rt.memory().load32(object + 0x14u);
            if (w == 480u && (h == 270u || h == 272u))
                rt.memory().store32(object + 4u, object);
        }
        std::cerr << "[tow1-ppt] load object=" << psprecomp::hex32(object);
        if (object != 0u && rt.memory().contains(object, 0x20u)) {
            const std::uint32_t file = rt.memory().load32(object);
            std::cerr << " file=" << psprecomp::hex32(file);
            if (file != 0u && rt.memory().contains(file + 0xB0u, 8u)) {
                std::cerr << " loadfn=" << psprecomp::hex32(rt.memory().load32(file + 0x60u))
                          << " uploadfn=" << psprecomp::hex32(rt.memory().load32(file + 0xB0u));
            }
            std::cerr << "\n[tow1-ppt]   object:";
            for (std::uint32_t i = 0u; i < 0x100u; i += 4u)
                std::cerr << " " << psprecomp::hex32(rt.memory().load32(object + i));
            if (file != 0u && rt.memory().contains(file, 0x100u)) {
                std::cerr << "\n[tow1-ppt]   fileobj:";
                for (std::uint32_t i = 0u; i < 0x100u; i += 4u)
                    std::cerr << " " << psprecomp::hex32(rt.memory().load32(file + i));
            }
        }
        std::cerr << "\n";
    }
}

void TitleScreenFeature::ppt_pre_chained_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t target_pc, std::uint32_t native_depth) {
    if (s_active_ != nullptr)
        s_active_->ppt_pre_chained(runtime, ctx, target_pc, native_depth);
}

void TitleScreenFeature::ppt_post_chained(
    psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
    std::uint32_t target_pc, std::uint32_t) {
    if (target_pc == 0x08AC5B70u) {
        const std::uint32_t file = ctx.gpr[2];
        std::cerr << "[tow1-ppt] file=" << psprecomp::hex32(file);
        if (file != 0u) {
            std::cerr << " vt=" << psprecomp::hex32(rt.memory().load32(file))
                      << " +4=" << psprecomp::hex32(rt.memory().load32(file + 4u))
                      << " +8=" << psprecomp::hex32(rt.memory().load32(file + 8u))
                      << " +C=" << psprecomp::hex32(rt.memory().load32(file + 0xCu));
            const std::uint32_t sub = rt.memory().load32(file + 4u);
            if (sub != 0u && rt.memory().contains(sub, 0x40u)) {
                std::cerr << "\n[tow1-ppt]   sub:";
                for (std::uint32_t i = 0u; i < 0x40u; i += 4u)
                    std::cerr << " " << psprecomp::hex32(rt.memory().load32(sub + i));
            }
        }
        std::cerr << "\n";
    } else if (target_pc == 0x08B0F7B0u) {
        const std::uint32_t rect = rt.memory().contains(0x000E9480u, 4u)
            ? rt.memory().load32(0x000E9480u) : 0u;
        std::cerr << "[tow1-render] FUN_08B0F7B0 ret=" << psprecomp::hex32(ctx.gpr[2])
                  << " rect=" << psprecomp::hex32(rect)
                  << " title=" << psprecomp::hex32(rt.memory().load32(0x08DB61D0u))
                  << "\n";
    } else if (target_pc == 0x08B0F57Cu) {
        if (tow1::env_present("PSPRECOMP_TOW1_PPT_UPLOAD") &&
            last_ppt_object_ != 0u)
            upload_title_ppt(rt, last_ppt_object_, "BNG");
        const std::uint32_t texture = ctx.gpr[2];
        std::cerr << "[tow1-ppt] loader result=" << psprecomp::hex32(texture)
                  << " file=" << psprecomp::hex32(ctx.gpr[4]);
        if (texture != 0u && rt.memory().contains(texture, 0x40u)) {
            std::cerr << "\n[tow1-ppt]   texture:";
            for (std::uint32_t i = 0u; i < 0x40u; i += 4u)
                std::cerr << " " << psprecomp::hex32(rt.memory().load32(texture + i));
        }
        std::cerr << "\n";
    }
}

void TitleScreenFeature::ppt_post_chained_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t target_pc, std::uint32_t native_depth) {
    if (s_active_ != nullptr)
        s_active_->ppt_post_chained(runtime, ctx, target_pc, native_depth);
}

void TitleScreenFeature::register_hle(psprecomp::Runtime &runtime) {
    // The runtime hook setters are process-global; the runtime parameter is
    // kept in the interface for symmetry with the other feature modules.
    (void)runtime;
    s_active_ = this;
    // Optional PPT_SUBOBJ model: when the title renderer enters FUN_08B0F7B0
    // with a0 = sprite object, substitute the remembered PPT object+4 (its
    // sub-object) so the title sprite draws through the expected path.
    if (tow1::env_present("PSPRECOMP_TOW1_PPT_SUBOBJ")) {
        psprecomp::set_runtime_pre_dispatch_hook(
            &TitleScreenFeature::ppt_subobj_pre_dispatch_entry);
    }
    // Optional PPT_UPLOAD periodic scan: look for the decompressed title.arc
    // BNG PPT block in guest RAM (EZBIND header at +0, "BNG_for_" signature at
    // +0x110) and upload its surface before the guest loader presents it.
    if (tow1::env_present("PSPRECOMP_TOW1_PPT_UPLOAD")) {
        psprecomp::set_runtime_pre_dispatch_hook(
            &TitleScreenFeature::ppt_upload_pre_dispatch_entry);
    }
    // Optional PPT_DIAG call probes around the title's synchronous open
    // wrapper (0x08AC5B70), sprite renderer (0x08B0F7B0 / 0x08B0C7A4), PPT
    // upload/init routine (0x08B0CA9C) and PPT load object routine (0x08B0F57C).
    if (tow1::env_present("PSPRECOMP_TOW1_PPT_DIAG")) {
        psprecomp::set_runtime_pre_chained_call_hook(
            &TitleScreenFeature::ppt_pre_chained_entry);
        psprecomp::set_runtime_post_chained_call_hook(
            &TitleScreenFeature::ppt_post_chained_entry);
    }
}

void TitleScreenFeature::force_title_node(psprecomp::Runtime &runtime) {
    // Resolve the title task object at 0x08D42228, its intrusive-list sentinel
    // at task+60, the first list node (sentinel->next), the element stored at
    // node+8 and that element's visibility object at element+48; set the
    // visible byte at vis+4 to 1.
    auto &memory = runtime.memory();
    if (!memory.contains(0x08D42228u, 4u)) return;
    const std::uint32_t obj1 = memory.load32(0x08D42228u);
    if (obj1 == 0u || !memory.contains(obj1 + 60u, 4u)) return;
    const std::uint32_t sentinel = memory.load32(obj1 + 60u);
    if (sentinel == 0u || !memory.contains(sentinel, 4u)) return;
    const std::uint32_t node = memory.load32(sentinel);
    if (node == 0u || node == sentinel || !memory.contains(node + 8u, 4u)) return;
    const std::uint32_t element = memory.load32(node + 8u);
    if (element == 0u || !memory.contains(element + 48u, 4u)) return;
    const std::uint32_t vis = memory.load32(element + 48u);
    if (vis != 0u && memory.contains(vis + 4u, 1u)) memory.store8(vis + 4u, 1u);
}

void TitleScreenFeature::force_title_node_visible(psprecomp::Runtime &runtime) {
    // The GE-side probe only fires during the title transition window: the
    // title appears after the opening movie/OSK present counts around 3600.
    if (!tow1::env_present("PSPRECOMP_TOW1_FORCE_TITLE_NODE") ||
        window_post_osk_present_count() <= 3600u) return;
    force_title_node(runtime);
}

void TitleScreenFeature::dump_transition_state(psprecomp::Runtime &runtime) {
    if (!tow1::env_present("PSPRECOMP_TOW1_TRANSITION_DUMP")) return;
    const auto &memory = runtime.memory();
    // Dump 16-byte-aligned 32-bit words from `from` to `to` inclusive-exclusive.
    const auto dump = [&memory](std::uint32_t from, std::uint32_t to) {
        for (std::uint32_t at = from; at < to; at += 16u) {
            std::cerr << "[transition] " << psprecomp::hex32(at) << ":";
            for (std::uint32_t offset = 0; offset < 16u; offset += 4u)
                std::cerr << " " << psprecomp::hex32(memory.load32(at + offset));
            std::cerr << "\n";
        }
    };
    // Task queue head and queue array (0x08D42224 head, 0x08D42228.. task slots).
    dump(0x08D42224u, 0x08D422A4u);
    const std::uint32_t queue = memory.load32(0x08D42224u);
    std::cerr << "[transition] queue=" << psprecomp::hex32(queue) << "\n";
    if (memory.contains(queue, 0x80u)) dump(queue, queue + 0x80u);
    // Title GE display list, texture, PPT texture object buffer, sprite
    // objects and archive pointers captured during title bring-up.
    std::cerr << "[transition] title GE list:\n";
    dump(0x08E0F740u, 0x08E0F940u);
    std::cerr << "[transition] title texture:\n";
    dump(0x08FD45C0u, 0x08FD4640u);
    std::cerr << "[transition] ppt texture object buffer:\n";
    dump(0x08EA0700u, 0x08EA0780u);
    std::cerr << "[transition] title sprite object:\n";
    dump(0x08E97600u, 0x08E97700u);
    dump(0x08E98160u, 0x08E98260u);
    dump(0x09FEF900u, 0x09FEFA00u);
    dump(0x08BAE750u, 0x08BAE7D0u);
    std::cerr << "[transition] title clut:\n";
    dump(0x08FF4400u, 0x08FF4480u);
    // Locate relocated pointers to the first gzip magic word at 0x08088B1F
    // inside the title.arc buffer candidates.
    std::cerr << "[transition] gzip title.arc candidates:";
    for (std::uint32_t at = 0x08000000u; at < 0x0A000000u; at += 4u) {
        if (memory.load32(at) == 0x08088B1Fu)
            std::cerr << " " << psprecomp::hex32(at);
    }
    std::cerr << "\n[transition] title archive buffer:\n";
    dump(0x09C60000u, 0x09C60400u);
    // Candidate pointers to the literal "BNG_for.psp.ptt" (title PPT asset).
    std::cerr << "[transition] BNG filename candidates:";
    for (std::uint32_t at = 0x08000000u; at < 0x0A000000u; at += 4u) {
        if (memory.load32(at) == 0x5F474E42u &&
            memory.load32(at + 4u) == 0x5F726F66u &&
            memory.load32(at + 8u) == 0x2E707370u &&
            memory.load32(at + 12u) == 0x00747070u)
            std::cerr << " " << psprecomp::hex32(at);
    }
    std::cerr << "\n";
}

} // namespace tow1::features::title_screen
