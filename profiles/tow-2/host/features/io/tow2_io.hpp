#pragma once

#include "psprecomp/runtime.hpp"
#include "psprecomp/elf32.hpp"
#include "kernel/tow2_scheduler.hpp"
#include "features/gameplay/tow2_character_creation.hpp"
#include "features/gameplay/tow2_intro_movie.hpp"
#include "features/gameplay/tow2_title_screen.hpp"
#include "tow2_ezbind.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

// File-system, module-loader and EZBIND I/O HLE for Tales of the World:
// Radiant Mythology 2.
//
// Owns:
//   * IoFileMgrForUser: guest file descriptors backed by host files,
//     asynchronous read results, the raw "disc0:" UMD block device addressed in
//     2048-byte sectors, directory handles, stat records, devctl/ioctl;
//   * raw UMD image lookup (PSPRECOMP_TOW2_ISO or <game_root>/../tow2.iso),
//     path translation through Runtime::translate_path and native EZBIND
//     archive indexing for opened .arc files;
//   * ModuleMgrForUser bookkeeping plus the plain-ELF libfile.prx secondary
//     module loaded at 0x08000000 and its isolated export wrapper;
//   * sceUmdUser's permanently-ready disc contract.
//
// Cross-feature notifications are explicit constructor dependencies:
// opening a .pmf reports its packet count to IntroMovieFeature; a large raw
// device read reports the charmake archive to CharacterCreationFeature and the
// title archive buffer to TitleScreenFeature. The diagnostics feature receives
// archive-open inspection through inspect_archive_entry().
//
// Guest records written
// ---------------------
//   SceIoStat (88 bytes)   mode at +0, size u64 at +8/+12
//   SceIoDirent (352 bytes) mode at +0, size at +8/+12, name at +88
//   async result           returned through sceIoWaitAsyncCB's u64 out pointer
//
// Environment knobs
// -----------------
//   PSPRECOMP_FILE_DIAG=1     log opens/reads/lseeks/devctl/ezbind skips
//   PSPRECOMP_MODULE_DIAG=1   log module load/start requests
//   PSPRECOMP_TOW2_ISO=<path> override the UMD ISO image path
namespace tow2::features::io {

class IoFeature {
public:
    IoFeature(Scheduler &scheduler,
              intro_movie::IntroMovieFeature &intro_movie,
              character_creation::CharacterCreationFeature &character_creation,
              title_screen::TitleScreenFeature &title_screen);
    IoFeature(const IoFeature &) = delete;
    IoFeature &operator=(const IoFeature &) = delete;

    // Installs IoFileMgrForUser, ModuleMgrForUser, libfile and sceUmdUser
    // handlers. Must be called once from register_hle.
    void register_hle(psprecomp::Runtime &runtime);

    // Sets the end of the main executable image used by
    // sceKernelGetModuleIdByAddress.
    void set_module_end(std::uint32_t module_end) { module_end_ = module_end; }

    // Loads and relocates libfile.prx at 0x08000000 when present.
    void load_libfile_module(psprecomp::Runtime &runtime,
                             const std::filesystem::path &path);

    // Function-pointer trampoline used by DiagnosticsFeature's archive-open
    // trace (matches DiagnosticsFeature::ArchiveInspector).
    static void inspect_archive_entry(const std::filesystem::path &host_path,
                                      const std::string &psp_path);

private:
    // Open guest file descriptor backed by a host ifstream.
    //   device - true for the raw UMD block device "disc0:" (reads count
    //            2048-byte sectors and are served from the ISO image)
    //   async_result - completion value returned by sceIoWaitAsyncCB/poll
    struct FileHandle {
        std::ifstream stream;
        std::uint64_t size{};      // file size in bytes (from host filesystem)
        std::uint64_t position{};  // current read/write offset
        std::string psp_path;      // PSP path used to open (diagnostics/ezbind)
        std::int64_t async_result{0};
        bool writable{};           // O_WRONLY/O_RDWR open
        bool device{};             // raw disc0: sector device
    };

    // Open directory handle for sceIoDopen/Dread/Dclose.
    struct DirHandle {
        std::vector<std::filesystem::directory_entry> entries;
        std::size_t next{}; // next entry index to return
    };

    // A guest PRX/module registered through ModuleMgrForUser.
    struct LoadedModule {
        std::string path;
    };

    bool file_diag() const { return file_diag_; }
    bool module_diag() const { return module_diag_; }

    bool is_device_root(const std::string &psp_path);
    const EzbindArchive *find_ezbind_archive(const std::string &psp_path);
    void inspect_ezbind_archive(const std::filesystem::path &host_path,
                                const std::string &psp_path);
    std::filesystem::path umd_image_path(psprecomp::Runtime &runtime);
    std::int32_t open_host_file(psprecomp::Runtime &runtime,
                                const std::string &psp_path,
                                std::uint32_t flags);
    std::int32_t read_host_file(psprecomp::Runtime &runtime, std::int32_t fd,
                                std::uint32_t buffer, std::uint32_t size,
                                std::uint32_t caller_ra);

    void register_io_hle(psprecomp::Runtime &runtime);
    void register_module_hle(psprecomp::Runtime &runtime);
    void register_umd_hle(psprecomp::Runtime &runtime);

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
    void libfile_export(psprecomp::Runtime &runtime,
                        psprecomp::AllegrexContext &ctx);

    Scheduler &scheduler_;
    intro_movie::IntroMovieFeature &intro_movie_;
    character_creation::CharacterCreationFeature &character_creation_;
    title_screen::TitleScreenFeature &title_screen_;
    bool file_diag_ = false;
    bool module_diag_ = false;

    std::unordered_map<std::int32_t, FileHandle> files_;
    std::int32_t next_fd_ = 3;
    std::uint64_t read_diag_count_ = 0;
    std::uint64_t lseek_diag_count_ = 0;
    std::unordered_map<std::string, EzbindArchive> ezbind_archives_;

    std::unordered_map<std::int32_t, DirHandle> dirs_;
    std::int32_t next_dir_fd_ = 0x100;

    std::unordered_map<std::int32_t, LoadedModule> loaded_modules_;
    std::int32_t next_module_uid_ = 0x700;
    std::uint32_t module_end_ = psprecomp::kDefaultPspUserLoadBase;

    std::uint32_t libfile_gp_ = 0u;
    std::uint32_t libfile_stack_top_ = 0u;
    bool libfile_loaded_ = false;

    static IoFeature *s_active_;
};

} // namespace tow2::features::io
