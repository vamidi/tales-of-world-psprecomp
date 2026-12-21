# Tales of the World: Radiant Mythology 3 -- PSPRecomp profile wiring.
#
# The profile is bootstrap-safe: the decrypted EBOOT, generated AOT corpus and
# host are local inputs. A configure succeeds with a status message when the
# corpus has not been generated yet, and Tow3Native is added as soon as
# generated/*.cpp and host/*.cpp exist.

set(TOW3_PROFILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

file(GLOB TOW3_GENERATED CONFIGURE_DEPENDS "${TOW3_PROFILE_DIR}/generated/*.cpp")
if(NOT TOW3_GENERATED)
    message(STATUS
        "tow-3: generated/ is empty; Tow3Native is not part of this build.\n"
        "       Generate the corpus with:\n"
        "         psp_recomp profiles/tow-3/game/NPJH50353_EBOOT.BIN --auto profiles/tow-3/generated 0x08804000 0x2000\n"
        "       (or: cmake --build <build-dir> --target tow3_generate)")
endif()

# Host code shared by the Windows and Switch executables. Explicit rather than
# a glob so the platform-specific entry point, presenter and font rasterizer
# stay out of the devkitA64 link.
set(TOW3_HOST_SOURCES
    host/tow3_bootstrap.cpp
    host/tow3_hle.cpp
    host/tow3_isolated_aot.cpp
    host/kernel/tow3_memory_partitions.cpp
    host/kernel/tow3_scheduler.cpp
    host/kernel/tow3_kernel_objects.cpp
    host/kernel/tow3_kernel.cpp
    host/features/system/tow3_display.cpp
    host/features/system/tow3_ge_hle.cpp
    host/features/system/tow3_system_services.cpp
    host/features/system/tow3_rtc.cpp
    host/features/system/tow3_utility.cpp
    host/features/input/tow3_pad_input.cpp
    host/features/audio/tow3_audio.cpp
    host/features/io/tow3_io.cpp
    host/features/gameplay/tow3_intro_movie.cpp
    host/features/gameplay/tow3_title_screen.cpp
    host/features/gameplay/tow3_character_creation.cpp
    host/features/gameplay/tow3_field.cpp
    host/features/gameplay/tow3_skit.cpp
    host/features/diagnostics/tow3_diagnostics.cpp
    host/tow3_libfont.cpp
    host/tow3_audio_mix.cpp
    host/tow3_mpeg.cpp
    host/tow3_atrac.cpp
    host/tow3_atrac_stream.cpp
    host/tow3_ezbind.cpp
    host/tow3_ge.cpp
    host/tow3_window.cpp
    host/ge/tow3_ge_renderer.cpp
    host/ge/tow3_ge_vertex.cpp
    host/ge/tow3_ge_clut.cpp
    host/ge/tow3_ge_stubs.cpp)

set(TOW3_HOST_SOURCES_ABSOLUTE "")
foreach(_tow3_host_source IN LISTS TOW3_HOST_SOURCES)
    list(APPEND TOW3_HOST_SOURCES_ABSOLUTE
        "${TOW3_PROFILE_DIR}/${_tow3_host_source}")
endforeach()
set(TOW3_HOST_SOURCES "${TOW3_HOST_SOURCES_ABSOLUTE}")

# ---------------------------------------------------------------------------
# Corpus compile target
# ---------------------------------------------------------------------------
if(TOW3_GENERATED)
    add_library(Tow3Corpus OBJECT ${TOW3_GENERATED})
    target_include_directories(Tow3Corpus PRIVATE
        "${TOW3_PROFILE_DIR}/generated")
    target_link_libraries(Tow3Corpus PRIVATE psprecomp_core)

    if(MSVC)
        target_compile_definitions(Tow3Corpus PRIVATE _CRT_SECURE_NO_WARNINGS)
        if(PSPRECOMP_GENERATED_OPT_LEVEL STREQUAL "0")
            set(TOW3_CORPUS_OPT "/Od")
        elseif(PSPRECOMP_GENERATED_OPT_LEVEL STREQUAL "3")
            set(TOW3_CORPUS_OPT "/Ox")
        else()
            set(TOW3_CORPUS_OPT "/O${PSPRECOMP_GENERATED_OPT_LEVEL}")
        endif()
        # Keep generated units at /Ob0 for bring-up: ToW-sized units can reach
        # gigabytes of peak compiler memory once inlining is raised.
        set_source_files_properties(${TOW3_GENERATED} PROPERTIES COMPILE_OPTIONS
            "${TOW3_CORPUS_OPT};/Ob0;/bigobj;/EHsc;/W0;${PSPRECOMP_MSVC_MP_FLAG}")
    elseif(NINTENDO_SWITCH)
        set(TOW3_NX_GENERATED_OPT "-O1" CACHE STRING
            "Optimization flags for the Switch generated AOT units")
        set_source_files_properties(${TOW3_GENERATED} PROPERTIES COMPILE_OPTIONS
            "${TOW3_NX_GENERATED_OPT};-g0;-Wno-everything")
    else()
        set_source_files_properties(${TOW3_GENERATED} PROPERTIES COMPILE_OPTIONS
            "-O2;-g0")
    endif()
endif()

# ---------------------------------------------------------------------------
# Nintendo Switch (devkitA64 / libnx)
# ---------------------------------------------------------------------------
if(NINTENDO_SWITCH)
    add_executable(Tow3NX
        host/nx/nx_main.cpp
        host/nx/nx_platform.cpp
        host/nx/tow3_window_nx.cpp
        host/nx/tow3_hostfont_nx.cpp
        host/nx/tow3_audio_nx.cpp
        ${TOW3_HOST_SOURCES}
        $<TARGET_OBJECTS:Tow3Corpus>)

    target_include_directories(Tow3NX PRIVATE
        "${TOW3_PROFILE_DIR}/host"
        "${TOW3_PROFILE_DIR}/host/ge"
        "${TOW3_PROFILE_DIR}/host/nx"
        "${TOW3_PROFILE_DIR}/generated"
        "${DEVKITPRO}/portlibs/switch/include/freetype2")

    target_link_libraries(Tow3NX PRIVATE
        psprecomp_core
        -Wl,--start-group
        avformat avcodec avutil swscale swresample
        freetype png16 z bz2
        -Wl,--end-group)

    target_compile_options(Tow3NX PRIVATE -Wall -Wextra -Wno-unused-parameter)

    find_program(NX_NACPTOOL nacptool HINTS "${DEVKITPRO}/tools/bin" REQUIRED)
    find_program(NX_ELF2NRO elf2nro HINTS "${DEVKITPRO}/tools/bin" REQUIRED)
    set(NX_NACP "${CMAKE_BINARY_DIR}/Tow3NX.nacp")
    set(NX_NRO "${CMAKE_BINARY_DIR}/Tow3NX.nro")
    add_custom_command(TARGET Tow3NX POST_BUILD
        COMMAND "${NX_NACPTOOL}" --create
                "Tales of the World: Radiant Mythology 3"
                "PSPRecomp" "0.1.0" "${NX_NACP}"
                "--titleid=0100A2B0C0FF2003"
        COMMAND "${NX_ELF2NRO}" "$<TARGET_FILE:Tow3NX>" "${NX_NRO}"
                "--nacp=${NX_NACP}"
        COMMENT "Creating Tow3NX.nro"
        VERBATIM)
    set_target_properties(Tow3NX PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    return()
endif()

# ---------------------------------------------------------------------------
# Windows desktop build
# ---------------------------------------------------------------------------
if(TOW3_GENERATED)
    add_executable(Tow3Native
        host/main.cpp
        host/tow3_window_win32.cpp
        host/tow3_hostfont_win32.cpp
        host/tow3_audio_win32.cpp
        ${TOW3_HOST_SOURCES}
        $<TARGET_OBJECTS:Tow3Corpus>)

    target_include_directories(Tow3Native PRIVATE
        "${TOW3_PROFILE_DIR}/host"
        "${TOW3_PROFILE_DIR}/host/ge"
        "${TOW3_PROFILE_DIR}/generated")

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

    target_include_directories(Tow3Native PRIVATE "${FFMPEG_INCLUDE_DIR}")
    target_link_libraries(Tow3Native PRIVATE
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
            add_custom_command(TARGET Tow3Native POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${FFMPEG_RUNTIME_DLLS} "$<TARGET_FILE_DIR:Tow3Native>"
                COMMENT "Copying FFmpeg runtime DLLs")
        endif()
    endif()

    if(MSVC)
        target_compile_definitions(Tow3Native PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_options(Tow3Native PRIVATE /W4 /EHsc ${PSPRECOMP_MSVC_MP_FLAG})
    else()
        target_compile_options(Tow3Native PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    psprecomp_enable_host_avx(Tow3Native)

    set_target_properties(Tow3Native PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/bin")
endif()

# ---------------------------------------------------------------------------
# AOT corpus generation
# ---------------------------------------------------------------------------
set(PSPRECOMP_TOW3_EBOOT "${TOW3_PROFILE_DIR}/game/NPJH50353_EBOOT.BIN" CACHE FILEPATH
    "Decrypted Tales of the World: Radiant Mythology 3 executable")
set(PSPRECOMP_TOW3_LOAD_BASE "0x08804000" CACHE STRING
    "Guest load base for the tow-3 AOT corpus")
set(PSPRECOMP_TOW3_UNIT_SPAN "0x2000" CACHE STRING
    "Bytes per generated tow-3 AOT unit")

if(NOT EXISTS "${PSPRECOMP_TOW3_EBOOT}")
    message(STATUS
        "tow-3: executable not present yet (${PSPRECOMP_TOW3_EBOOT}).\n"
        "       tow3_generate requires the decrypted EBOOT and the framework psp_recomp tool.")
endif()

add_custom_target(tow3_generate
    COMMAND ${CMAKE_COMMAND} -E env
            "PSPRECOMP_EXTRA_FUNCTIONS_FILE=${TOW3_PROFILE_DIR}/extra_functions.txt"
            $<TARGET_FILE:psp_recomp> "${PSPRECOMP_TOW3_EBOOT}"
            --auto "${TOW3_PROFILE_DIR}/generated"
            "${PSPRECOMP_TOW3_LOAD_BASE}" "${PSPRECOMP_TOW3_UNIT_SPAN}"
    DEPENDS psp_recomp
    COMMENT "Generating tow-3 AOT corpus from ${PSPRECOMP_TOW3_EBOOT}"
    VERBATIM)
