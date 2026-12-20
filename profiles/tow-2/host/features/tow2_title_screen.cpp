// Title-screen feature implementation for Tales of the World: Radiant
// Mythology 2. See tow2_title_screen.hpp for the memory map and env knobs.
#include "tow2_title_screen.hpp"

#include "tow2_env.hpp"
#include "tow2_isolated_aot.hpp"

#include "psprecomp/common.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>

namespace tow2::features::title_screen {
namespace {

// Reserved guest entry addresses for the four title threads. They live in an
// unused high user-RAM range (0x0F000000..) and are registered as native AOT
// entry points so guest create/start calls can target them.
constexpr std::uint32_t kTitleCreatorThread = 0x0F000000u;
constexpr std::uint32_t kTitleStateThread = 0x0F000001u;
constexpr std::uint32_t kTitleThreadCreator = 0x0F000002u;
constexpr std::uint32_t kTitleState2Thread = 0x0F000003u;

// Return address used by the thread entry stubs (address 0 is the thread
// return trampoline registered by the scheduler).
constexpr std::uint32_t kThreadReturnPc = 0x00000000u;
// Sentinel `ra` for isolated guest calls: never a registered function, so the
// isolated dispatcher stops when the callee returns.
constexpr std::uint32_t kIsolatedReturnSentinel = 0xDEADBEEFu;

// Run one isolated guest routine through the shared helper.
bool isolated(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
              std::uint32_t entry, int max_steps, const char *tag) {
    return run_isolated_aot(runtime, ctx, entry, kIsolatedReturnSentinel,
                            max_steps, tag);
}

} // namespace

TitleScreenFeature *TitleScreenFeature::s_active_ = nullptr;

TitleScreenFeature::TitleScreenFeature(Scheduler &scheduler,
                                       MemoryPartitions &partitions)
    : scheduler_(scheduler), partitions_(partitions) {}

// Create and immediately start a guest thread through the scheduler bridge.
// Returns the created uid (positive) or the negative guest error code.
std::int32_t TitleScreenFeature::spawn_thread(psprecomp::Runtime &runtime,
                                              std::uint32_t entry,
                                              std::uint32_t priority,
                                              std::uint32_t stack_size) {
    const std::int32_t uid =
        scheduler_.create_guest_thread(runtime, entry, priority, stack_size);
    if (uid > 0) scheduler_.start_guest_thread(runtime, uid);
    return uid;
}

void TitleScreenFeature::seed_ge_context(psprecomp::Runtime &runtime) {
    if (!runtime.memory().contains(0x08D030D0u, 0x34u)) return;
    const std::uint32_t scratch = partitions_.reserve_anonymous(
        runtime, 0x40u, scheduler_.next_stack_top());
    if (scratch == 0u) return;
    runtime.memory().store32(0x08D03100u, scratch);
    std::cerr << "[tow2-title] seeded GE context="
              << psprecomp::hex32(scratch) << "\n";
}

// Entry for 0x0F000000: the title creator thread. It passes the active scene
// object (or the recorded title object as fallback) to guest routine
// 0x0896FEC4 and returns through the thread trampoline.
void TitleScreenFeature::title_creator_thread_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t fallback =
        s_active_ != nullptr ? s_active_->title_object_ : 0u;
    const std::uint32_t scene =
        runtime.memory().contains(0x08D14F2Cu, 4u)
            ? runtime.memory().load32(0x08D14F2Cu) : fallback;
    ctx.gpr[4] = scene;
    ctx.gpr[5] = 0u;
    ctx.gpr[6] = 0u;
    ctx.gpr[7] = 0u;
    ctx.gpr[31] = kThreadReturnPc;
    ctx.pc = 0x0896FEC4u;
}

// Entry for 0x0F000001: the title state thread. Reads the state manager from
// 0x08D14F54 and enters guest routine 0x08813874(manager, 0).
void TitleScreenFeature::title_state_thread_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t manager =
        runtime.memory().contains(0x08D14F54u, 4u)
            ? runtime.memory().load32(0x08D14F54u) : 0u;
    std::cerr << "[tow2-title] state manager=" << psprecomp::hex32(manager) << "\n";
    ctx.gpr[4] = manager;
    ctx.gpr[5] = 0u;
    ctx.gpr[31] = kThreadReturnPc;
    ctx.pc = 0x08813874u;
}

// Entry for 0x0F000002: calls the title object's creator method
// 0x08A4B168(title_object, 5).
void TitleScreenFeature::title_thread_creator_entry(
    psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t title_object =
        s_active_ != nullptr ? s_active_->title_object_ : 0u;
    std::cerr << "[tow2-title] direct title creator object="
              << psprecomp::hex32(title_object) << "\n";
    ctx.gpr[4] = title_object;
    ctx.gpr[5] = 5u;
    ctx.gpr[31] = kThreadReturnPc;
    ctx.pc = 0x08A4B168u;
}

// Entry for 0x0F000003: runs the title state machine with mode 1 at
// 0x08813F00(0, 1) and logs the scene state before entering.
void TitleScreenFeature::title_state2_thread_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    log_scene_state(runtime, "state2");
    std::cerr << "[tow2-title] state2 mode=1\n";
    ctx.gpr[4] = 0u;
    ctx.gpr[5] = 1u;
    ctx.gpr[31] = kThreadReturnPc;
    ctx.pc = 0x08813F00u;
}

// Diagnostic no-op for the guest GE draw routine 0x08A76ED8. The title
// renderer calls it with a null GE context and would fault on real hardware
// state that the host GE stub does not set up; returning v0=0 lets the title
// frame loop continue while the actual rasterizer is exercised elsewhere.
void TitleScreenFeature::ge_draw_stub(psprecomp::Runtime &,
                                      psprecomp::AllegrexContext &ctx) {
    static bool logged = false;
    if (!logged) {
        logged = true;
        std::cerr << "[tow2-ge] stubbing guest draw with null GE context\n";
    }
    ctx.set_gpr(2, 0u);
    ctx.pc = ctx.gpr[31];
}

void TitleScreenFeature::register_hle(psprecomp::Runtime &runtime) {
    s_active_ = this;
    if (!tow2::env_present("PSPRECOMP_TOW2_TITLE_TRIGGER")) return;

    // The four title threads are only reachable when the title trigger model
    // is enabled; register their native entry points first.
    runtime.register_function(kTitleCreatorThread, &TitleScreenFeature::title_creator_thread_entry,
                              "tow2_title_creator_thread");
    runtime.register_function(kTitleStateThread, &TitleScreenFeature::title_state_thread_entry,
                              "tow2_title_state_thread");
    runtime.register_function(kTitleThreadCreator, &TitleScreenFeature::title_thread_creator_entry,
                              "tow2_title_thread_creator");
    runtime.register_function(kTitleState2Thread, &TitleScreenFeature::title_state2_thread_entry,
                              "tow2_title_state2_thread");
    if (tow2::env_present("PSPRECOMP_TOW2_GE_DRAW_STUB")) {
        runtime.register_function(0x08A76ED8u, &TitleScreenFeature::ge_draw_stub,
                                  "tow2_ge_draw_stub");
    }
}

bool TitleScreenFeature::on_sound_thread_deleted(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    bool mount_thread_started = false;
    if (!tow2::env_present("PSPRECOMP_TOW2_TITLE_TRIGGER")) return false;

    // The title object is published at 0x08D14F10 when the opening movie
    // ends. Record it and the current scene object (0x08D14F2C).
    const std::uint32_t title_object =
        runtime.memory().contains(0x08D14F10u, 4u)
            ? runtime.memory().load32(0x08D14F10u) : 0u;
    title_object_ = title_object;
    const std::uint32_t scene_object =
        runtime.memory().contains(0x08D14F2Cu, 4u)
            ? runtime.memory().load32(0x08D14F2Cu) : 0u;
    std::uint32_t scene_id = 0xFFFFFFFFu;
    if (scene_object != 0u &&
        runtime.memory().contains(scene_object + 4u, 2u)) {
        scene_id = runtime.memory().load16(scene_object + 4u);
    }
    std::cerr << "[tow2-title] scene object="
              << psprecomp::hex32(scene_object)
              << " id=" << psprecomp::hex32(scene_id) << "\n";

    // Optional pointer scan: where was the title activation function
    // 0x08970A00 stored? (It has no normal caller in the static image.)
    if (tow2::env_present("PSPRECOMP_TOW2_SCAN_FN_PTR")) {
        constexpr std::uint32_t kActivationPc = 0x08970A00u;
        for (std::uint32_t address = 0x08800000u;
             address < 0x0A000000u; address += 4u) {
            if (!runtime.memory().contains(address, 4u)) continue;
            if (runtime.memory().load32(address) == kActivationPc) {
                std::cerr << "[tow2-fnptr] 0x08970A00 at="
                          << psprecomp::hex32(address) << "\n";
            }
        }
    }

    // Diagnostic/model: the title scene needs its active byte at scene+0x3C80
    // set to 1. Force it when zero so the scene update runs.
    if (scene_object != 0u &&
        runtime.memory().contains(scene_object + 0x3C80u, 1u)) {
        const std::uint8_t active =
            runtime.memory().load8(scene_object + 0x3C80u);
        std::cerr << "[tow2-title] scene active="
                  << static_cast<unsigned>(active) << "\n";
        if (active == 0u) {
            runtime.memory().store8(scene_object + 0x3C80u, 1u);
            std::cerr << "[tow2-title] forced scene active=1\n";
        }
    }

    // Optional scene id override (0..27) for testing a different scene.
    if (const char *scene_id_text = tow2::env_value("PSPRECOMP_TOW2_SCENE_ID")) {
        if (scene_object != 0u &&
            runtime.memory().contains(scene_object + 4u, 2u)) {
            char *end = nullptr;
            const unsigned long value = std::strtoul(scene_id_text, &end, 0);
            if (end != scene_id_text && *end == '\0' && value < 28u) {
                runtime.memory().store16(
                    scene_object + 4u, static_cast<std::uint16_t>(value));
                std::cerr << "[tow2-title] forced scene id=" << value << "\n";
            }
        }
    }

    // Optional diagnostic dump of the embedded asset container vtable
    // (title+12032; state word at container+1228) plus two engine flags
    // (0x08CAE068, 0x08CAE070, 0x08CAE060).
    if (tow2::env_present("PSPRECOMP_TOW2_TITLE_VTABLE") &&
        title_object != 0u &&
        runtime.memory().contains(title_object + 12032u + 4u, 4u)) {
        const std::uint32_t container = title_object + 12032u;
        const std::uint32_t vtable = runtime.memory().load32(container);
        std::cerr << "[tow2-vt] container=" << psprecomp::hex32(container)
                  << " vtable=" << psprecomp::hex32(vtable)
                  << " state="
                  << psprecomp::hex32(
                         runtime.memory().load32(container + 1228u))
                  << "\n";
        std::cerr << "[tow2-flags] b68="
                  << static_cast<unsigned>(runtime.memory().load8(0x08CAE068u))
                  << " b70="
                  << static_cast<unsigned>(runtime.memory().load8(0x08CAE070u))
                  << " w60="
                  << psprecomp::hex32(runtime.memory().load32(0x08CAE060u))
                  << "\n";
        for (std::uint32_t index = 0; index < 32u; ++index) {
            if (!runtime.memory().contains(vtable + index * 4u, 4u)) break;
            std::cerr << "[tow2-vt] +" << index * 4u << " = "
                      << psprecomp::hex32(
                             runtime.memory().load32(vtable + index * 4u))
                      << "\n";
        }
    }

    // Probe the real scene-change path used by the title script at
    // 0x0897C684: scene = 0x08AC5428(); 0x08814628(scene, 1).
    if (tow2::env_present("PSPRECOMP_TOW2_SCENE_START")) {
        psprecomp::AllegrexContext manager_ctx = ctx;
        manager_ctx.set_gpr(4, 0u);
        manager_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
        const bool manager_ok = isolated(runtime, manager_ctx, 0x08AC5428u,
                                         200000, "scene-manager");
        const std::uint32_t scene_manager = manager_ctx.gpr[2];
        std::cerr << "[tow2-scene] manager ok=" << (manager_ok ? 1 : 0)
                  << " value=" << psprecomp::hex32(scene_manager) << "\n";
        psprecomp::AllegrexContext start_ctx = ctx;
        start_ctx.set_gpr(4, scene_manager);
        start_ctx.set_gpr(29, ctx.gpr[29] - 0x4000u);
        if (tow2::env_present("PSPRECOMP_TOW2_SCENE_REG")) {
            psprecomp::AllegrexContext reg_ctx = ctx;
            reg_ctx.set_gpr(4, scene_manager);
            reg_ctx.set_gpr(5, 0u);
            reg_ctx.set_gpr(6, 0u);
            reg_ctx.set_gpr(7, scene_manager); // candidate scene object
            reg_ctx.set_gpr(8, 0u);
            reg_ctx.set_gpr(9, 0u);
            reg_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
            const bool reg_ok = isolated(runtime, reg_ctx, 0x08814AECu,
                                         200000, "scene-reg");
            std::cerr << "[tow2-scene] register ok=" << (reg_ok ? 1 : 0)
                      << " object=" << psprecomp::hex32(scene_manager)
                      << " fields=" << psprecomp::hex32(
                             runtime.memory().load32(scene_manager + 15340u))
                      << "," << psprecomp::hex32(
                             runtime.memory().load32(scene_manager + 15348u))
                      << "\n";
        }
        // Try the three start modes (0, 1, 2) to find the one that advances
        // the title; each runs in a copy of the outer context.
        for (std::uint32_t mode = 0; mode < 3u; ++mode) {
            start_ctx.set_gpr(4, scene_manager);
            start_ctx.set_gpr(5, mode);
            const bool start_ok = isolated(runtime, start_ctx, 0x08814628u,
                                           2000000, "scene-start");
            std::cerr << "[tow2-scene] start(" << mode
                      << ") ok=" << (start_ok ? 1 : 0)
                      << " ret=" << psprecomp::hex32(start_ctx.gpr[2])
                      << " pc=" << psprecomp::hex32(start_ctx.pc) << "\n";
            log_scene_state(runtime, "after-start");
        }
    }

    // Clear the movie-finished flag at title+0x4F68 so the title frame runs.
    if (title_object != 0u &&
        runtime.memory().contains(title_object + 0x4F68u, 1u)) {
        runtime.memory().store8(title_object + 0x4F68u, 0u);
        std::cerr << "[tow2-title] cleared movie flag object="
                  << psprecomp::hex32(title_object) << "\n";
    }
    if (title_object != 0u) {
        if (tow2::env_present("PSPRECOMP_TOW2_GE_DRAW_STUB")) {
            runtime.register_function(0x08A76ED8u, &TitleScreenFeature::ge_draw_stub,
                                      "tow2_ge_draw_stub_trigger");
        }
        // Seed a zeroed GE context for the title's first draw. The scratch
        // block is carved from the partition arena and its pointer stored at
        // 0x08D03100 when the descriptor area exists.
        seed_ge_context(runtime);

        // Run the title load routine 0x08A4B0FC(title_object).
        psprecomp::AllegrexContext load_ctx = ctx;
        load_ctx.set_gpr(4, title_object);
        load_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
        const bool load_ok = isolated(runtime, load_ctx, 0x08A4B0FCu,
                                      200000, "load");
        std::cerr << "[tow2-title] load ok=" << (load_ok ? 1 : 0)
                  << " object=" << psprecomp::hex32(title_object) << "\n";

        // Optional probe of the engine's synchronous open wrapper at
        // 0x08A7384C with "title/title.arc" (string at 0x08C23BB0).
        if (tow2::env_present("PSPRECOMP_TOW2_TITLE_ARC_OPEN")) {
            psprecomp::AllegrexContext arc_ctx = ctx;
            arc_ctx.set_gpr(4, 0x08C23BB0u); // "title/title.arc"
            arc_ctx.set_gpr(5, 0u);
            arc_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
            const bool open_ok = isolated(runtime, arc_ctx, 0x08A7384Cu,
                                          200000, "open");
            std::cerr << "[tow2-title] title.arc open ok="
                      << (open_ok ? 1 : 0)
                      << " ret=" << psprecomp::hex32(arc_ctx.gpr[2])
                      << "\n";
        }

        // Optional probe of the title archive mount routine 0x088206D8
        // ("title/title.arc" -> mount point "TitleArchive/"). It is only
        // referenced through relocated data, so the normal boot path never
        // calls it in the native port.
        if (tow2::env_present("PSPRECOMP_TOW2_TITLE_MOUNT")) {
            psprecomp::AllegrexContext mount_ctx = ctx;
            mount_ctx.set_gpr(4, 0u);
            mount_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
            const bool mount_ok = isolated(runtime, mount_ctx, 0x088206D8u,
                                           200000, "mount");
            std::cerr << "[tow2-title] mount ok=" << (mount_ok ? 1 : 0)
                      << " ret=" << psprecomp::hex32(mount_ctx.gpr[2]) << "\n";
        }

        // Run the mount routine as a real guest thread when it needs to wait
        // on a worker semaphore (the isolated dispatcher never yields to
        // other guest threads).
        if (tow2::env_present("PSPRECOMP_TOW2_TITLE_MOUNT_THREAD")) {
            const std::int32_t mount_uid =
                spawn_thread(runtime, 0x088206D8u, 17u, 0x4000u);
            if (mount_uid > 0) {
                std::cerr << "[tow2-title] mount thread uid=" << mount_uid
                          << "\n";
                mount_thread_uid_ = mount_uid;
                mount_thread_started = true;
                if (tow2::env_present("PSPRECOMP_TOW2_HOLD_USER_MAIN"))
                    scheduler_.hold_user_main_for_mount();
            } else {
                std::cerr << "[tow2-title] mount thread create failed="
                          << psprecomp::hex32(static_cast<std::uint32_t>(mount_uid))
                          << "\n";
            }
        }

        // Probe the engine VFS mount table after the title mount:
        // manager = 0x08AC5338(); 0x08A59378(manager, "TitleArchive/water_02.ppt").
        if (tow2::env_present("PSPRECOMP_TOW2_VFS_FIND")) {
            psprecomp::AllegrexContext mgr_ctx = ctx;
            mgr_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
            const bool mgr_ok = isolated(runtime, mgr_ctx, 0x08AC5338u,
                                         200000, "manager");
            const std::uint32_t manager = mgr_ctx.gpr[2];
            std::cerr << "[tow2-vfs] manager ok=" << (mgr_ok ? 1 : 0)
                      << " value=" << psprecomp::hex32(manager) << "\n";
            psprecomp::AllegrexContext find_ctx = ctx;
            find_ctx.set_gpr(4, manager);
            find_ctx.set_gpr(5, 0x08C239A4u); // "TitleArchive/water_02.ppt"
            find_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
            const bool find_ok = isolated(runtime, find_ctx, 0x08A59378u,
                                          200000, "find");
            std::cerr << "[tow2-vfs] find ok=" << (find_ok ? 1 : 0)
                      << " ret=" << psprecomp::hex32(find_ctx.gpr[2]) << "\n";
        }

        // Drive the engine's own synchronous open wrapper (0x08A7384C) with
        // the full disc path; proves the path is reachable through guest code
        // before the host parses the container.
        if (tow2::env_present("PSPRECOMP_TOW2_EZBIND_PROBE")) {
            constexpr char kTitleArchive[] =
                "disc0:/PSP_GAME/USRDIR/title/title.arc";
            const std::uint32_t text = ctx.gpr[29] - 0x80u;
            bool writable = runtime.memory().contains(text, sizeof(kTitleArchive));
            for (std::size_t i = 0; writable && i < sizeof(kTitleArchive); ++i) {
                runtime.memory().store8(text + static_cast<std::uint32_t>(i),
                                        static_cast<std::uint8_t>(kTitleArchive[i]));
            }
            psprecomp::AllegrexContext open_ctx = ctx;
            open_ctx.set_gpr(4, text);
            open_ctx.set_gpr(5, 1u);
            open_ctx.set_gpr(6, 0u);
            open_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
            const bool open_ok = isolated(runtime, open_ctx, 0x08A7384Cu,
                                          200000, "ezbind-open");
            std::cerr << "[tow2-title] title.arc guest open ok="
                      << (open_ok ? 1 : 0)
                      << " fd=" << psprecomp::hex32(open_ctx.gpr[2]) << "\n";
        }

        // Normal handoff: unless the mount thread probe took over, spawn the
        // four title threads (priority 17, 16 KiB stacks; state2 32 KiB).
        if (!tow2::env_present("PSPRECOMP_TOW2_TITLE_MOUNT_THREAD")) {
            const std::int32_t creator_uid =
                spawn_thread(runtime, kTitleCreatorThread, 17u, 0x4000u);
            if (creator_uid > 0) {
                std::cerr << "[tow2-title] creator uid=" << creator_uid
                          << " object=" << psprecomp::hex32(title_object)
                          << "\n";
            } else {
                std::cerr << "[tow2-title] creator create failed="
                          << psprecomp::hex32(static_cast<std::uint32_t>(creator_uid))
                          << "\n";
            }

            const std::int32_t state_uid =
                spawn_thread(runtime, kTitleStateThread, 17u, 0x4000u);
            if (state_uid > 0) {
                std::cerr << "[tow2-title] state uid=" << state_uid << "\n";
            } else {
                std::cerr << "[tow2-title] state create failed="
                          << psprecomp::hex32(static_cast<std::uint32_t>(state_uid))
                          << "\n";
            }

            const std::int32_t title_uid =
                spawn_thread(runtime, kTitleThreadCreator, 17u, 0x4000u);
            if (title_uid > 0) {
                std::cerr << "[tow2-title] title uid=" << title_uid << "\n";
            } else {
                std::cerr << "[tow2-title] title create failed="
                          << psprecomp::hex32(static_cast<std::uint32_t>(title_uid))
                          << "\n";
            }

            const std::int32_t state2_uid =
                spawn_thread(runtime, kTitleState2Thread, 17u, 0x8000u);
            if (state2_uid > 0) {
                std::cerr << "[tow2-title] state2 uid=" << state2_uid << "\n";
            } else {
                std::cerr << "[tow2-title] state2 create failed="
                          << psprecomp::hex32(static_cast<std::uint32_t>(state2_uid))
                          << "\n";
            }
        }
    }
    return mount_thread_started;
}

void TitleScreenFeature::scan_title_pointers(psprecomp::Runtime &runtime) {
    // Relocated pointers to the three title asset-name strings live in the
    // image; log where they are so the asset lookup path can be traced.
    constexpr std::uint32_t kTitleArcString = 0x08C239B0u;
    constexpr std::uint32_t kTitlePmfString = 0x08C239A6u;
    constexpr std::uint32_t kTitleTableString = 0x08C23960u;
    for (std::uint32_t address = 0x08800000u; address < 0x0A000000u; address += 4u) {
        if (!runtime.memory().contains(address, 4u)) continue;
        const std::uint32_t value = runtime.memory().load32(address);
        if (value == kTitleArcString || value == kTitlePmfString ||
            value == kTitleTableString) {
            std::cerr << "[tow2-scan] ptr=" << psprecomp::hex32(value)
                      << " at=" << psprecomp::hex32(address) << "\n";
        }
    }
    // Title state globals: active scene, state manager, title object, GE ctx.
    constexpr std::uint32_t kStateSlots[] = {
        0x08D14F2Cu, 0x08D14F54u, 0x08D14F10u, 0x08D03100u};
    for (const std::uint32_t slot : kStateSlots) {
        if (!runtime.memory().contains(slot, 4u)) continue;
        const std::uint32_t value = runtime.memory().load32(slot);
        std::cerr << "[tow2-state] [" << psprecomp::hex32(slot)
                  << "]=" << psprecomp::hex32(value);
        if (value != 0u && runtime.memory().contains(value, 8u)) {
            std::cerr << " +0=" << psprecomp::hex32(runtime.memory().load32(value))
                      << " +4=" << psprecomp::hex32(runtime.memory().load32(value + 4u));
        }
        std::cerr << "\n";
    }
}

std::uint32_t TitleScreenFeature::title_object() const {
    return title_object_;
}

void TitleScreenFeature::note_title_archive_loaded(std::uint32_t buffer,
                                                    std::uint32_t bytes) {
    title_archive_buffer_ = buffer;
    title_archive_bytes_ = bytes;
}

std::uint32_t TitleScreenFeature::title_archive_buffer() const {
    return title_archive_buffer_;
}

std::uint32_t TitleScreenFeature::title_archive_bytes() const {
    return title_archive_bytes_;
}

std::int32_t TitleScreenFeature::mount_thread_uid() const {
    return mount_thread_uid_;
}

void TitleScreenFeature::set_mount_thread_uid(std::int32_t uid) {
    mount_thread_uid_ = uid;
}

void TitleScreenFeature::log_scene_state(psprecomp::Runtime &runtime, const char *tag) {
    // Active scene pointer at 0x08D14F2C; its id is a u16 at +4.
    const std::uint32_t scene =
        runtime.memory().contains(0x08D14F2Cu, 4u)
            ? runtime.memory().load32(0x08D14F2Cu) : 0u;
    std::uint32_t id = 0xFFFFFFFFu;
    if (scene != 0u && runtime.memory().contains(scene + 4u, 2u)) {
        id = runtime.memory().load16(scene + 4u);
    }
    std::cerr << "[tow2-title] " << tag << " scene="
              << psprecomp::hex32(scene)
              << " id=" << psprecomp::hex32(id) << "\n";
}

} // namespace tow2::features::title_screen
