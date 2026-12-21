# Tales of the World: Radiant Mythology 2 -- PSPRecomp profile wiring.
#
# This profile is bootstrap-safe on purpose: the decrypted EBOOT, the generated
# AOT corpus and the profile host are local inputs and may not exist yet. A
# configure with -DPSPRECOMP_PROFILE=tow-2 therefore succeeds with a status
# message, and Tow2Native is added as soon as generated/*.cpp and host/*.cpp
# are present (file(GLOB CONFIGURE_DEPENDS) picks them up on the next build).

set(TOW2_PROFILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

file(GLOB TOW2_GENERATED CONFIGURE_DEPENDS "${TOW2_PROFILE_DIR}/generated/*.cpp")
if(NOT TOW2_GENERATED)
    message(STATUS
        "tow-2: generated/ is empty; Tow2Native is not part of this build.\n"
        "       Generate the corpus with:\n"
        "         psp_recomp profiles/tow-2/game/eboot.dec --auto profiles/tow-2/generated 0x08804000 0x2000\n"
        "       (or: cmake --build <build-dir> --target tow2_generate)")
endif()

# Host code shared by the Windows and Switch executables.  Explicit rather than
# a glob: the Windows-only entry point, presenter and font rasterizer must not
# leak into the devkitA64 link.
set(TOW2_HOST_SOURCES
    host/tow2_bootstrap.cpp
    host/tow2_hle.cpp
    host/tow2_isolated_aot.cpp
    host/kernel/tow2_memory_partitions.cpp
    host/kernel/tow2_scheduler.cpp
    host/kernel/tow2_kernel_objects.cpp
    host/kernel/tow2_kernel.cpp
    host/features/input/tow2_pad_input.cpp
    host/features/gameplay/tow2_intro_movie.cpp
    host/features/gameplay/tow2_title_screen.cpp
    host/features/gameplay/tow2_character_creation.cpp
    host/features/gameplay/tow2_field.cpp
    host/features/diagnostics/tow2_diagnostics.cpp
    host/features/gameplay/tow2_skit.cpp
    host/features/audio/tow2_audio.cpp
    host/features/io/tow2_io.cpp
    host/tow2_libfont.cpp
    host/tow2_audio_mix.cpp
    host/tow2_mpeg.cpp
    host/tow2_atrac.cpp
    host/tow2_atrac_stream.cpp
    host/tow2_ezbind.cpp
    host/tow2_ge.cpp
    host/tow2_window.cpp
    host/ge/tow2_ge_renderer.cpp
    host/ge/tow2_ge_vertex.cpp
    host/ge/tow2_ge_clut.cpp
    host/ge/tow2_ge_stubs.cpp)

set(TOW2_HOST_SOURCES_ABSOLUTE "")
foreach(_tow2_host_source IN LISTS TOW2_HOST_SOURCES)
    list(APPEND TOW2_HOST_SOURCES_ABSOLUTE
        "${TOW2_PROFILE_DIR}/${_tow2_host_source}")
endforeach()
set(TOW2_HOST_SOURCES "${TOW2_HOST_SOURCES_ABSOLUTE}")

file(GLOB TOW2_MODULE_GENERATED CONFIGURE_DEPENDS
    "${TOW2_PROFILE_DIR}/generated_libfile/*.cpp")

# ---------------------------------------------------------------------------
# Corpus compile targets
#
# Compiles every generated unit once and feeds those objects to the host
# executable.  The generated units are large, so the default level is kept low
# on Switch for bring-up.
# ---------------------------------------------------------------------------
if(TOW2_GENERATED)
    add_library(Tow2Corpus OBJECT ${TOW2_GENERATED})
    target_include_directories(Tow2Corpus PRIVATE
        "${TOW2_PROFILE_DIR}/generated")
    target_link_libraries(Tow2Corpus PRIVATE psprecomp_core)

    if(MSVC)
        target_compile_definitions(Tow2Corpus PRIVATE _CRT_SECURE_NO_WARNINGS)
        if(PSPRECOMP_GENERATED_OPT_LEVEL STREQUAL "0")
            set(TOW2_CORPUS_OPT "/Od")
        elseif(PSPRECOMP_GENERATED_OPT_LEVEL STREQUAL "3")
            set(TOW2_CORPUS_OPT "/Ox")
        else()
            set(TOW2_CORPUS_OPT "/O${PSPRECOMP_GENERATED_OPT_LEVEL}")
        endif()
        # Keep generated units at /Ob0 for the first bring-up: several ToW-sized
        # units reach gigabytes of peak compiler memory once inlining is raised.
        set_source_files_properties(${TOW2_GENERATED} PROPERTIES COMPILE_OPTIONS
            "${TOW2_CORPUS_OPT};/Ob0;/bigobj;/EHsc;/W0;${PSPRECOMP_MSVC_MP_FLAG}")
    elseif(NINTENDO_SWITCH)
        # 568 units; -O2 multiplies both compile time and compiler RAM.  Measure
        # before raising the level.
        set(TOW2_NX_GENERATED_OPT "-O1" CACHE STRING
            "Optimization flags for the Switch generated AOT units")
        set_source_files_properties(${TOW2_GENERATED} PROPERTIES COMPILE_OPTIONS
            "${TOW2_NX_GENERATED_OPT};-g0;-Wno-everything")
    else()
        set_source_files_properties(${TOW2_GENERATED} PROPERTIES COMPILE_OPTIONS
            "-O2;-g0")
    endif()
endif()

# Secondary module corpus: libfile.prx is a plain ELF and is executed at
# 0x08000000 instead of being HLE-stubbed. Its generated symbols are prefixed
# with "libfile_" so they can coexist with the main EBOOT corpus.
if(TOW2_MODULE_GENERATED)
    add_library(Tow2ModuleCorpus OBJECT ${TOW2_MODULE_GENERATED})
    target_include_directories(Tow2ModuleCorpus PRIVATE
        "${TOW2_PROFILE_DIR}/generated_libfile")
    target_link_libraries(Tow2ModuleCorpus PRIVATE psprecomp_core)
    if(MSVC)
        target_compile_definitions(Tow2ModuleCorpus PRIVATE _CRT_SECURE_NO_WARNINGS)
        set_source_files_properties(${TOW2_MODULE_GENERATED} PROPERTIES COMPILE_OPTIONS
            "${TOW2_CORPUS_OPT};/Ob0;/bigobj;/EHsc;/W0;${PSPRECOMP_MSVC_MP_FLAG}")
    elseif(NINTENDO_SWITCH)
        set_source_files_properties(${TOW2_MODULE_GENERATED} PROPERTIES COMPILE_OPTIONS
            "${TOW2_NX_GENERATED_OPT};-g0;-Wno-everything")
    else()
        set_source_files_properties(${TOW2_MODULE_GENERATED} PROPERTIES COMPILE_OPTIONS
            "-O2;-g0")
    endif()
endif()

set(TOW2_MODULE_OBJECTS "")
if(TARGET Tow2ModuleCorpus)
    set(TOW2_MODULE_OBJECTS $<TARGET_OBJECTS:Tow2ModuleCorpus>)
endif()

# ---------------------------------------------------------------------------
# Nintendo Switch (devkitA64 / libnx)
# ---------------------------------------------------------------------------
if(NINTENDO_SWITCH)
    add_executable(Tow2NX
        host/nx/nx_main.cpp
        host/nx/nx_platform.cpp
        host/nx/tow2_window_nx.cpp
        host/nx/tow2_hostfont_nx.cpp
        host/nx/tow2_audio_nx.cpp
        ${TOW2_HOST_SOURCES}
        $<TARGET_OBJECTS:Tow2Corpus>
        ${TOW2_MODULE_OBJECTS})

    target_include_directories(Tow2NX PRIVATE
        "${TOW2_PROFILE_DIR}/host"
        "${TOW2_PROFILE_DIR}/host/ge"
        "${TOW2_PROFILE_DIR}/host/nx"
        "${TOW2_PROFILE_DIR}/generated"
        "${DEVKITPRO}/portlibs/switch/include/freetype2")

    # FFmpeg and FreeType come from devkitPro portlibs; the platform module
    # already adds -L${DEVKITPRO}/portlibs/switch/lib.  A link group resolves
    # the static archives' circular dependencies (FreeType -> libpng -> z).
    target_link_libraries(Tow2NX PRIVATE
        psprecomp_core
        -Wl,--start-group
        avformat avcodec avutil swscale swresample
        freetype png16 z bz2
        -Wl,--end-group)

    target_compile_options(Tow2NX PRIVATE -Wall -Wextra -Wno-unused-parameter)

    # devkitPro's CMake helpers are not usable from this custom toolchain, so
    # the NACP + NRO are produced directly with the switch-tools binaries.
    find_program(NX_NACPTOOL nacptool HINTS "${DEVKITPRO}/tools/bin" REQUIRED)
    find_program(NX_ELF2NRO elf2nro HINTS "${DEVKITPRO}/tools/bin" REQUIRED)
    set(NX_NACP "${CMAKE_BINARY_DIR}/Tow2NX.nacp")
    set(NX_NRO "${CMAKE_BINARY_DIR}/Tow2NX.nro")
    add_custom_command(TARGET Tow2NX POST_BUILD
        COMMAND "${NX_NACPTOOL}" --create
                "Tales of the World: Radiant Mythology 2"
                "PSPRecomp" "0.1.0" "${NX_NACP}"
                "--titleid=0100A2B0C0FF2002"
        COMMAND "${NX_ELF2NRO}" "$<TARGET_FILE:Tow2NX>" "${NX_NRO}"
                "--nacp=${NX_NACP}"
        COMMENT "Creating Tow2NX.nro"
        VERBATIM)
    set_target_properties(Tow2NX PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    return()
endif()

# ---------------------------------------------------------------------------
# Windows desktop build
# ---------------------------------------------------------------------------
if(TOW2_GENERATED)
    add_executable(Tow2Native
        host/main.cpp
        host/tow2_window_win32.cpp
        host/tow2_hostfont_win32.cpp
        host/tow2_audio_win32.cpp
        ${TOW2_HOST_SOURCES}
        $<TARGET_OBJECTS:Tow2Corpus>
        ${TOW2_MODULE_OBJECTS})

    target_include_directories(Tow2Native PRIVATE
        "${TOW2_PROFILE_DIR}/host"
        "${TOW2_PROFILE_DIR}/host/ge"
        "${TOW2_PROFILE_DIR}/generated")

    # FFmpeg is used by the profile's PSMF/MPEG and ATRAC3+ players. The
    # shared LGPL build from WinGet includes import libraries and DLLs; set
    # FFMPEG_ROOT to override auto-detection.
    set(FFMPEG_ROOT "" CACHE PATH "FFmpeg installation root")
    if(NOT FFMPEG_ROOT)
        if(DEFINED ENV{FFMPEG_ROOT})
            set(FFMPEG_ROOT "$ENV{FFMPEG_ROOT}")
        else()
            file(GLOB _ffmpeg_headers
                "$ENV{LOCALAPPDATA}/Microsoft/WinGet/Packages/BtbN.FFmpeg*/*/include/libavcodec/avcodec.h")
            if(_ffmpeg_headers)
                list(GET _ffmpeg_headers 0 _ffmpeg_header)
                get_filename_component(_ffmpeg_include "${_ffmpeg_header}" DIRECTORY)
                get_filename_component(_ffmpeg_include "${_ffmpeg_include}" DIRECTORY)
                get_filename_component(FFMPEG_ROOT "${_ffmpeg_include}" DIRECTORY)
            endif()
        endif()
    endif()

    find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h HINTS "${FFMPEG_ROOT}/include")
    find_library(FFMPEG_AVFORMAT_LIBRARY avformat HINTS "${FFMPEG_ROOT}/lib")
    find_library(FFMPEG_AVCODEC_LIBRARY avcodec HINTS "${FFMPEG_ROOT}/lib")
    find_library(FFMPEG_AVUTIL_LIBRARY avutil HINTS "${FFMPEG_ROOT}/lib")
    find_library(FFMPEG_SWSCALE_LIBRARY swscale HINTS "${FFMPEG_ROOT}/lib")
    find_library(FFMPEG_SWRESAMPLE_LIBRARY swresample HINTS "${FFMPEG_ROOT}/lib")
    if(NOT FFMPEG_INCLUDE_DIR OR NOT FFMPEG_AVFORMAT_LIBRARY OR
       NOT FFMPEG_AVCODEC_LIBRARY OR NOT FFMPEG_AVUTIL_LIBRARY OR
       NOT FFMPEG_SWSCALE_LIBRARY OR NOT FFMPEG_SWRESAMPLE_LIBRARY)
        message(FATAL_ERROR
            "FFmpeg headers/libraries not found. Set FFMPEG_ROOT to an FFmpeg "
            "shared build containing include/ and lib/.")
    endif()

    target_include_directories(Tow2Native PRIVATE "${FFMPEG_INCLUDE_DIR}")
    target_link_libraries(Tow2Native PRIVATE
        psprecomp_core
        $<$<PLATFORM_ID:Windows>:gdi32>
        $<$<PLATFORM_ID:Windows>:user32>
        $<$<PLATFORM_ID:Windows>:winmm>
        "${FFMPEG_AVFORMAT_LIBRARY}"
        "${FFMPEG_AVCODEC_LIBRARY}"
        "${FFMPEG_AVUTIL_LIBRARY}"
        "${FFMPEG_SWSCALE_LIBRARY}"
        "${FFMPEG_SWRESAMPLE_LIBRARY}")

    if(WIN32 AND FFMPEG_ROOT AND EXISTS "${FFMPEG_ROOT}/bin")
        file(GLOB FFMPEG_RUNTIME_DLLS "${FFMPEG_ROOT}/bin/*.dll")
        if(FFMPEG_RUNTIME_DLLS)
            add_custom_command(TARGET Tow2Native POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${FFMPEG_RUNTIME_DLLS} "$<TARGET_FILE_DIR:Tow2Native>"
                COMMENT "Copying FFmpeg runtime DLLs")
        endif()
    endif()

    if(MSVC)
        target_compile_definitions(Tow2Native PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_options(Tow2Native PRIVATE /W4 /EHsc ${PSPRECOMP_MSVC_MP_FLAG})
    else()
        target_compile_options(Tow2Native PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    psprecomp_enable_host_avx(Tow2Native)

    set_target_properties(Tow2Native PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/bin")
endif()

# ---------------------------------------------------------------------------
# AOT corpus generation
#
# The corpus is a checked-in profile artifact once generated; this target only
# re-creates it from the user's own decrypted executable. It is not part of ALL.
# ---------------------------------------------------------------------------
set(PSPRECOMP_TOW2_EBOOT "${TOW2_PROFILE_DIR}/game/eboot.dec" CACHE FILEPATH
    "Decrypted Tales of the World: Radiant Mythology 2 executable")
set(PSPRECOMP_TOW2_LOAD_BASE "0x08804000" CACHE STRING
    "Guest load base for the tow-2 AOT corpus")
set(PSPRECOMP_TOW2_UNIT_SPAN "0x2000" CACHE STRING
    "Bytes per generated tow-2 AOT unit")

if(NOT EXISTS "${PSPRECOMP_TOW2_EBOOT}")
    message(STATUS
        "tow-2: executable not present yet (${PSPRECOMP_TOW2_EBOOT}).\n"
        "       tow2_generate requires the decrypted EBOOT and the framework psp_recomp tool.")
endif()

add_custom_target(tow2_generate
    COMMAND $<TARGET_FILE:psp_recomp> "${PSPRECOMP_TOW2_EBOOT}"
            --auto "${TOW2_PROFILE_DIR}/generated"
            "${PSPRECOMP_TOW2_LOAD_BASE}" "${PSPRECOMP_TOW2_UNIT_SPAN}"
    DEPENDS psp_recomp
    COMMENT "Generating tow-2 AOT corpus from ${PSPRECOMP_TOW2_EBOOT}"
    VERBATIM)
