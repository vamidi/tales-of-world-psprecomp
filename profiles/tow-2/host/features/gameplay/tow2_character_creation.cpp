// Character-creation (charmake) feature implementation for ToW2.
//
// The overrides below replace chained-direct guest routines after running the
// original generated implementation, adding only the host-side completion
// model and optional traces described in tow2_character_creation.hpp.
#include "tow2_character_creation.hpp"

#include "tow2_env.hpp"

#include "generated_units.hpp"
#include "psprecomp/common.hpp"

#include <cstdint>
#include <iostream>

namespace tow2::features::character_creation {

CharacterCreationFeature *CharacterCreationFeature::s_active_ = nullptr;

CharacterCreationFeature::CharacterCreationFeature(Scheduler &scheduler)
    : scheduler_(scheduler) {}

void CharacterCreationFeature::note_archive_read(std::size_t bytes) {
    if (bytes >= 2000000u) archive_loaded_ = true;
}

bool CharacterCreationFeature::archive_loaded() const {
    return archive_loaded_;
}

std::uint32_t CharacterCreationFeature::character_object() const {
    return character_object_;
}

void CharacterCreationFeature::wait_pump_entry(psprecomp::Runtime &runtime,
                                                psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->wait_pump(runtime, ctx);
}

void CharacterCreationFeature::wait_state_entry(psprecomp::Runtime &runtime,
                                                 psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->wait_state(runtime, ctx);
}

void CharacterCreationFeature::sound_trace_entry(psprecomp::Runtime &runtime,
                                                  psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->sound_trace(runtime, ctx);
}

void CharacterCreationFeature::open_trace_entry(psprecomp::Runtime &runtime,
                                                 psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->open_trace(runtime, ctx);
}

void CharacterCreationFeature::character_alloc_entry(psprecomp::Runtime &runtime,
                                                      psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->character_alloc(runtime, ctx);
}

// Trace and model the charmake setup wait pump (0x08A703D8 = generated unit
// 0310 entry 42). The routine is called repeatedly from the wait loop at
// 0x089FB488 while the guest blocks; after running it we apply the completion
// model when the archive read has landed.
void CharacterCreationFeature::wait_pump(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx) {
    const std::uint32_t ra = ctx.gpr[31];
    // This pump is the game's per-frame sleep, so a time-gated log floods the
    // console for hours of emulated time. Keep the first few and then sample.
    if (pump_seen_++ < 5u ||
        (scheduler_.now_us() >= 10000000u && pump_seen_ % 2000000u == 0u)) {
        std::cerr << "[tow2-wait] pump ra=" << psprecomp::hex32(ra)
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " uid=" << scheduler_.current_uid()
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0310_entry(runtime, ctx, 42u, view);

    // Modeled charmake completion: the wait loop at 0x089FB488 pumps with
    // s0 = the wait object and polls [s0+3168] (the loading flag word). Once
    // the 2.8 MB archive read has landed, clear the loading bit so setup can
    // continue. PSPRECOMP_TOW2_CHARMAKE_WAIT=1 disables this unless
    // CHARMAKE_COMPLETE=1.
    const bool completion_enabled =
        !tow2::env_present("PSPRECOMP_TOW2_CHARMAKE_WAIT") ||
        tow2::env_present("PSPRECOMP_TOW2_CHARMAKE_COMPLETE");
    if (completion_enabled && ra == 0x089FB498u && archive_loaded_) {
        const std::uint32_t object = ctx.gpr[16];
        if (object != 0u && runtime.memory().contains(object + 3168u, 4u)) {
            const std::uint32_t word = runtime.memory().load32(object + 3168u);
            if ((word & 1u) != 0u) {
                runtime.memory().store32(object + 3168u, word & ~1u);
                std::cerr << "[tow2-charmake] cleared loading flag obj="
                          << psprecomp::hex32(object)
                          << " word=" << psprecomp::hex32(word)
                          << " -> " << psprecomp::hex32(word & ~1u)
                          << " t_us=" << scheduler_.now_us() << "\n";
            }
        }
    }

    // Diagnostic: watch the menu's cached button word at 0x08D4F6DC and dump
    // the menu object state when it changes (PSPRECOMP_TOW2_MENU_DIAG=1).
    if (tow2::env_present("PSPRECOMP_TOW2_MENU_DIAG") && ra == 0x089F5F50u) {
        std::uint32_t buttons = 0u;
        if (runtime.memory().contains(0x08D4F6DCu, 4u))
            buttons = runtime.memory().load32(0x08D4F6DCu);
        if (buttons != menu_last_buttons_) {
            const std::uint32_t object = ctx.gpr[16];
            std::uint32_t fields[6]{};
            if (object != 0u && runtime.memory().contains(object, 0x40u)) {
                for (std::uint32_t index = 0u; index < 6u; ++index)
                    fields[index] = runtime.memory().load32(object + index * 4u);
            }
            std::uint32_t cursor = 0u;
            if (object != 0u && runtime.memory().contains(object + 0x6394u, 4u))
                cursor = runtime.memory().load32(object + 0x6394u);
            std::cerr << "[tow2-menu] buttons="
                      << psprecomp::hex32(buttons)
                      << " obj=" << psprecomp::hex32(object)
                      << " f0=" << psprecomp::hex32(fields[0])
                      << " f1=" << psprecomp::hex32(fields[1])
                      << " f2=" << psprecomp::hex32(fields[2])
                      << " f3=" << psprecomp::hex32(fields[3])
                      << " f4=" << psprecomp::hex32(fields[4])
                      << " f5=" << psprecomp::hex32(fields[5])
                      << " +6394=" << psprecomp::hex32(cursor)
                      << " gpr19=" << psprecomp::hex32(ctx.gpr[19])
                      << " gpr20=" << psprecomp::hex32(ctx.gpr[20])
                      << " t_us=" << scheduler_.now_us() << "\n";
            menu_last_buttons_ = buttons;
        }
    }

    // Diagnostic: log the charmake manager state word at manager+0x1C when it
    // changes (PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE=1).
    if (tow2::env_present("PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE") &&
        ra == 0x089F5F50u) {
        const std::uint32_t manager = ctx.gpr[20];
        std::uint32_t state = 0u;
        if (manager != 0u && runtime.memory().contains(manager + 0x1Cu, 4u))
            state = runtime.memory().load32(manager + 0x1Cu);
        if (state != ui_last_state_) {
            std::uint32_t pad = 0u;
            if (runtime.memory().contains(0x08D4F6D0u, 4u))
                pad = runtime.memory().load32(0x08D4F6D0u);
            std::cerr << "[tow2-ui] mgr=" << psprecomp::hex32(manager)
                      << " +1C=" << psprecomp::hex32(state)
                      << " pad=" << psprecomp::hex32(pad)
                      << " t_us=" << scheduler_.now_us() << "\n";
            ui_last_state_ = state;
        }
    }
}

// Trace the load-state query at 0x08A6FEC0 (unit 0309 entry 400) when
// PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE=1.
void CharacterCreationFeature::wait_state(psprecomp::Runtime &runtime,
                                           psprecomp::AllegrexContext &ctx) {
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0309_entry(runtime, ctx, 400u, view);
    const std::uint32_t ra = ctx.gpr[31];
    if (state_seen_++ < 5u || scheduler_.now_us() >= 10000000u) {
        std::cerr << "[tow2-wait] state ra=" << psprecomp::hex32(ra)
                  << " v0=" << psprecomp::hex32(ctx.gpr[2])
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
}

// Trace the charmake sound helper at 0x08A4ADF8 (unit 0291 entry 158) when
// PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE=1.
void CharacterCreationFeature::sound_trace(psprecomp::Runtime &runtime,
                                            psprecomp::AllegrexContext &ctx) {
    std::cerr << "[tow2-wait] sound ra=" << psprecomp::hex32(ctx.gpr[31])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " a1=" << psprecomp::hex32(ctx.gpr[5])
              << " t_us=" << scheduler_.now_us() << "\n";
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0291_entry(runtime, ctx, 158u, view);
    std::cerr << "[tow2-wait] sound-ret v0=" << psprecomp::hex32(ctx.gpr[2])
              << " t_us=" << scheduler_.now_us() << "\n";
}

// Trace the charmake open helper at 0x08A599C0 (unit 0298 entry 455) when
// PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE=1.
void CharacterCreationFeature::open_trace(psprecomp::Runtime &runtime,
                                           psprecomp::AllegrexContext &ctx) {
    std::cerr << "[tow2-wait] open ra=" << psprecomp::hex32(ctx.gpr[31])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " a1=" << psprecomp::hex32(ctx.gpr[5])
              << " a2=" << psprecomp::hex32(ctx.gpr[6])
              << " t_us=" << scheduler_.now_us() << "\n";
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0298_entry(runtime, ctx, 455u, view);
    std::cerr << "[tow2-wait] open-ret v0=" << psprecomp::hex32(ctx.gpr[2])
              << " t_us=" << scheduler_.now_us() << "\n";
}

// Capture the charmake confirm's 25520-byte character allocation at
// 0x08A76974 (unit 0313 entry 86). The returned pointer is the player object
// later attached by the field control model.
void CharacterCreationFeature::character_alloc(psprecomp::Runtime &runtime,
                                                psprecomp::AllegrexContext &ctx) {
    const std::uint32_t size = ctx.gpr[4];
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0313_entry(runtime, ctx, 86u, view);
    if (size == 25520u) {
        character_object_ = ctx.gpr[2];
        std::cerr << "[tow2-charmake] character object="
                  << psprecomp::hex32(character_object_) << "\n";
    }
}

void CharacterCreationFeature::register_overrides(psprecomp::Runtime &runtime) {
    s_active_ = this;
    if (tow2::env_present("PSPRECOMP_TOW2_FIELD_CONTROL")) {
        runtime.register_function(0x08A76974u, &character_alloc_entry,
                                  "tow2_character_alloc_trace");
    }
    if (!tow2::env_present("PSPRECOMP_TOW2_CHARMAKE_WAIT") ||
        tow2::env_present("PSPRECOMP_TOW2_CHARMAKE_COMPLETE") ||
        tow2::env_present("PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE")) {
        runtime.register_function(0x08A703D8u, &wait_pump_entry,
                                  "tow2_charmake_wait_pump");
    }
    if (tow2::env_present("PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE")) {
        runtime.register_function(0x08A6FEC0u, &wait_state_entry,
                                  "tow2_charmake_wait_state");
        runtime.register_function(0x08A4ADF8u, &sound_trace_entry,
                                  "tow2_charmake_sound_trace");
        runtime.register_function(0x08A599C0u, &open_trace_entry,
                                  "tow2_charmake_open_trace");
    }
}

} // namespace tow2::features::character_creation
