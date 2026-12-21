#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>

// sceUtility HLE feature for Tales of the World: Radiant Mythology 3.
//
// Owns the non-interactive utility dialogs used during boot and character
// creation: module load/unload answers, system parameters, the savedata dialog
// completion state and the OSK name-entry dialog. Each dialog's state lives on
// this instance so the HLE core has no file-scope mutable state for it.
namespace tow3::features::utility {

class UtilityFeature {
public:
    UtilityFeature() = default;
    UtilityFeature(const UtilityFeature &) = delete;
    UtilityFeature &operator=(const UtilityFeature &) = delete;

    // Installs all sceUtility NID handlers. Must be called once before run.
    void register_hle(psprecomp::Runtime &runtime);

private:
    void get_system_param_int(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx);
    void get_system_param_string(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);
    void start_savedata(psprecomp::Runtime &runtime,
                        psprecomp::AllegrexContext &ctx);
    void savedata_status(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx);
    void finish_savedata(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx);
    void start_osk(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void update_osk(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void osk_status(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void shutdown_osk(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx);
    void start_message_dialog(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx);
    void message_dialog_status(psprecomp::Runtime &runtime,
                               psprecomp::AllegrexContext &ctx);

    std::int32_t savedata_status_ = 0;
    std::int32_t osk_status_ = 0;
    std::uint32_t osk_params_ = 0u;
    std::int32_t msgdialog_status_ = 0;
};

} // namespace tow3::features::utility
