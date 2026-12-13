# Self-contained devkitA64 toolchain for the Nintendo Switch build.
#
# devkitPro's own cmake scripts assume POSIX paths and older CMake; this file
# only needs the compiler, libnx and the portlibs.
#
# Usage:
#   cmake -S . -B out/tow-1-nx -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-switch.cmake \
#         -DPSPRECOMP_PROFILE=tow-1

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

if(DEFINED ENV{DEVKITPRO})
    string(REPLACE "\\" "/" _dkp "$ENV{DEVKITPRO}")
else()
    set(_dkp "C:/devkitPro")
endif()
set(DEVKITPRO "${_dkp}" CACHE PATH "devkitPro root")

set(CMAKE_C_COMPILER   "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-gcc.exe")
set(CMAKE_CXX_COMPILER "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-g++.exe")
set(CMAKE_AR           "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-ar.exe")
set(CMAKE_RANLIB       "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-ranlib.exe")
set(CMAKE_OBJCOPY      "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-objcopy.exe")
set(CMAKE_OBJDUMP      "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-objdump.exe")

# No running target during configuration: probe the compiler with static libs.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

# Consumed by the root and profile CMakeLists.
set(NINTENDO_SWITCH TRUE)

set(_nx_arch "-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -ftls-model=local-exec")
set(_nx_common "${_nx_arch} -ffunction-sections -fdata-sections -D__SWITCH__ -fPIE -I${DEVKITPRO}/libnx/include -I${DEVKITPRO}/portlibs/switch/include")

set(CMAKE_C_FLAGS_INIT   "${_nx_common}")
set(CMAKE_CXX_FLAGS_INIT "${_nx_common}")
set(CMAKE_EXE_LINKER_FLAGS_INIT
    "-specs=${DEVKITPRO}/libnx/switch.specs -L${DEVKITPRO}/libnx/lib -L${DEVKITPRO}/portlibs/switch/lib -Wl,--gc-sections")
set(CMAKE_C_STANDARD_LIBRARIES   "-lnx -lm" CACHE STRING "Switch standard libraries")
set(CMAKE_CXX_STANDARD_LIBRARIES "-lnx -lm" CACHE STRING "Switch standard libraries")

set(CMAKE_FIND_ROOT_PATH
    "${DEVKITPRO}/devkitA64"
    "${DEVKITPRO}/libnx"
    "${DEVKITPRO}/portlibs/switch")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)