#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iosfwd>
#include <string>
#include <unordered_map>
#include <vector>

// IoFileMgr + raw UMD disc device + ModuleMgr feature for ToW1.
//
// What this module owns
// ---------------------
//   * IoFileMgrForUser guest file descriptors backed by host ifstreams under
//     runtime.translate_path(psp_path) (open/close/read/write/lseek/getstat/
//     rename + async open/read/wait completion values);
//   * the raw UMD block device "disc0:" / device roots, served from the host
//     ISO image (PSPRECOMP_TOW1_ISO or <game_root>/../tow1.iso) where read
//     counts and lseek offsets are 2048-byte sectors and return values are
//     sector counts;
//   * directory handles for sceIoDopen/Dread/Dclose;
//   * ModuleMgrForUser module records, the libfont size override
//     (PSPRECOMP_TOW1_LIBFONT_SIZE), module start/stop/unload status writes,
//     and main-module id/address queries.
//
// When open_host_file() opens a host `.pmf` file it calls
// Callbacks::note_pmf_source so IntroMovieFeature records the actual movie
// file path and resets its PSMF stream accounting.
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_ISO=<path>
//       Override the host ISO image path used for raw disc0 reads.
//   PSPRECOMP_FILE_DIAG=1
//       Log open/contact/read/lseek/device operations (first 24 reads/lseeks,
//       plus every title.arc/umd read).
//   PSPRECOMP_MODULE_DIAG=1
//       Log sceKernelLoadModule/StartModule calls.
//   PSPRECOMP_TOW1_LIBFONT_SIZE=<bytes>
//       When loading a path containing "libfont", write this value to guest
//       0x08E0E3D4 (font memory size override).
namespace tow1::features::io_file {

class IoFileMgrFeature {
public:
    // Host services the I/O/module feature needs from the rest of the core.
    struct Callbacks {
        // Called when a guest .pmf file is opened, forwarding the host path.
        void (*note_pmf_source)(const std::string &host_path) = nullptr;
        // Current guest thread uid for read diagnostics.
        std::int32_t (*current_uid)() = nullptr;
        // Current guest thread name for read diagnostics.
        std::string (*current_thread_name)() = nullptr;
    };

    IoFileMgrFeature() = default;
    IoFileMgrFeature(const IoFileMgrFeature &) = delete;
    IoFileMgrFeature &operator=(const IoFileMgrFeature &) = delete;

    // Resets all descriptor/module tables and records the loaded image end as
    // the main-module address bound for sceKernelGetModuleIdByAddress.
    void initialize(std::uint32_t module_end);

    // Registers all IoFileMgrForUser and ModuleMgrForUser NID handlers. Must be
    // called once before runtime.run().
    void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

    // Prints the open-files section of the shutdown report.
    void report_state(std::ostream &out) const;

private:
    // One open guest file descriptor.
    //   device       - true for the raw disc0/UMD sector device
    //   async_result - completion value returned by sceIoWaitAsyncCB
    //   writable     - O_WRONLY/O_RDWR open
    struct FileHandle {
        std::ifstream stream;
        std::uint64_t size{};
        std::uint64_t position{};
        std::string psp_path;
        std::int64_t async_result{0};
        bool writable{};
        bool device{};
    };

    // Open guest directory handle for sceIoDopen/Dread/Dclose.
    struct DirHandle {
        std::vector<std::filesystem::directory_entry> entries;
        std::size_t next{};
    };

    // Module loaded through ModuleMgrForUser (only its PSP path is tracked).
    struct LoadedModule {
        std::string path;
    };

    [[nodiscard]] static bool file_diag();
    [[nodiscard]] static bool module_diag();

    // True when psp_path is just a device root like "disc0:/".
    [[nodiscard]] static bool is_device_root(const std::string &psp_path);
    // Host ISO path for the raw disc device.
    [[nodiscard]] static std::filesystem::path umd_image_path(
        psprecomp::Runtime &runtime);
    // Opens a guest path (raw UMD device or translated host file) and returns
    // the new guest fd or a negative PSP error code.
    std::int32_t open_host_file(psprecomp::Runtime &runtime,
                                const std::string &psp_path,
                                std::uint32_t flags);

    void io_open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_open_async(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx);
    void io_close(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_read(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_read_async(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx);
    void io_wait_async_cb(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);
    void io_lseek(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_getstat(psprecomp::Runtime &runtime,
                    psprecomp::AllegrexContext &ctx);
    void io_dopen(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_dread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_dclose(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_devctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_ioctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_write(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void io_rename(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    std::int32_t read_host_file(psprecomp::Runtime &runtime, std::int32_t fd,
                                std::uint32_t buffer, std::uint32_t size,
                                std::uint32_t caller_ra);

    void load_module(psprecomp::Runtime &runtime,
                     psprecomp::AllegrexContext &ctx);
    void start_module(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx);
    void stop_module(psprecomp::Runtime &runtime,
                     psprecomp::AllegrexContext &ctx);
    void unload_module(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx);
    void stop_unload_self_module_with_status(psprecomp::Runtime &runtime,
                                             psprecomp::AllegrexContext &ctx);

    Callbacks callbacks_{};

    std::unordered_map<std::int32_t, FileHandle> files_;
    std::int32_t next_fd_ = 3; // 0..2 are Stdio descriptors
    std::uint64_t read_diag_count_ = 0;
    std::uint64_t lseek_diag_count_ = 0;

    std::unordered_map<std::int32_t, DirHandle> dirs_;
    std::int32_t next_dir_fd_ = 0x100;

    std::unordered_map<std::int32_t, LoadedModule> loaded_modules_;
    std::int32_t next_module_uid_ = 0x400;
    std::uint32_t module_end_ = 0u; // loaded image end for module id query
    static constexpr std::uint32_t kMainModuleUid = 1u;
};

} // namespace tow1::features::io_file
